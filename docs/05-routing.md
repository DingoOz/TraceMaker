---
status: current
code: [src/route, src/passes]
---

# 05 — Routing

> Part of the TraceMaker plan. Start at [`../PLAN.md`](../PLAN.md).
> The stage list, cost formulas and acceptance rules of [`../cpp_autorouter_clean_sheet.md`](../cpp_autorouter_clean_sheet.md)
> §5 are adopted as written unless this document changes them. Read that document's §2 for the evidence
> (PathFinder, FGR, BoxRouter, AIR, TritonRoute-WXL, Contour, B-Escape, Yan & Wong, Lin et al.).

## 1. Principles

1. **Optimal search first.** Every single-connection search is an A* (or bidirectional A*) with an
   admissible, consistent heuristic, so it returns the *minimum-cost path under the current cost model*.
   What is not optimal is the joint problem; negotiation and learning (doc 06) close that gap.
2. **Escalate on failure, never repeat blindly.** Each connection climbs an escalation ladder (§6). Each
   failed rung writes a failure record. The next attempt reads them.
3. **Proofs, not timeouts, drive the expensive steps.** A placement ECO or a "placement-limited" verdict
   requires a proof that a cut is over-full or a window is infeasible.
4. **Octilinear, not Manhattan.** OrthoRoute (GPU PathFinder on a Manhattan H/V layer-pair lattice) is fast
   on regular backplanes but reaches only ~1–2% clean pass on mixed boards in PCBWorld. TraceMaker routes
   0/45/90° on every layer, with only a soft preferred-direction cost.
5. **The KiCad DRC is the judge.** Geometry is generated with the compiled KiCad rules and checked
   exactly before commit.

## 2. Representation for detailed routing (revision of clean-sheet §4.3/§5.4)

The clean-sheet design proposed a gridless corner-stitched tile-plane search. This plan changes the
order of implementation:

| Phase | Search space | Why |
|---|---|---|
| First | **Fine octilinear lattice + exact validation + gridless cleanup.** Per layer and clearance class, a bit-packed grid at pitch `p = gcd-friendly fraction of (width + clearance)`, typically 25–50 µm, plus **pin-access points** off-lattice at every pad (TritonRoute-style). Obstacles are rasterised *conservatively* from exact geometry bloated by `width/2 + clearance`. | Simple to make correct, maps onto GPU fields, deterministic, memory is abundant (a 300 × 300 mm, 12-layer board at 25 µm is 1.7 G cells = 216 MB as 1 bit/cell/class) |
| Later (portfolio arm) | **Gridless tile plane** (Contour-style corner stitching) | Better on irregular fine-pitch geometry; added once the lattice router is benchmarked |

Conservative rasterisation can only make the router miss tight gaps, never create violations; the
cleanup stage (§8) recovers the gaps gridlessly, and the last-gasp stage retries at half pitch in a window.
Every committed segment is validated by exact integer geometry against the R-tree before commit.

## 3. Escape (fanout) planning

As clean-sheet §5.2 (min-cost flow with diagonal capacity, Yan & Wong; layer/order from Ozdal & Wong and
Lin et al.; negotiated fallback). Additions:
- **Escape templates from the knowledge base** (doc 06 tier 3): a successful escape pattern for a footprint
  geometry + rule class is reused as the first candidate on later boards.
- Escape solving for each dense part is independent → run in parallel.
- Built so far: version 1, reserved corridors (§12); version 2, the min-cost-flow channel and layer assignment
  above for deep arrays, opt-in (§14). The negotiated-congestion fallback is not built.

## 4. Global routing

As clean-sheet §5.3, with:
- **3-D tile graph** with tile ≈ 8–10 track pitches; capacity per edge from the free cross-section after
  pads and keepouts (exact, from the R-tree), via capacity per tile.
- **Steiner topology**: rectilinear Steiner trees from FLUTE (Flute3, BSD-3, as in OpenROAD `stt`), adjusted
  for 45° segments; re-derived when pins merge. GeoSteiner is not used (CC BY-NC licence).
- **GPU acceleration** (doc 07): pattern routing (L/Z shapes, all layers) for all two-pin connections in one
  batch, then GPU sweep-based maze routing (GAMER-style) for the overflowed ones, in batches of
  connections whose bounding boxes do not overlap. CPU A* is the reference and the fallback.
- **Output**: corridors, preferred via tiles, and an overflow map written into the history map `h`.

## 5. Detailed routing

### 5.1 Cost of a step on layer L

```
cost = len · (1 + w_dir·[against preferred direction]) · (1 + w_h · h(tile)) · corridor_factor
     + bend_cost(angle)            // 45° turn cheap, 90° dearer, 135° forbidden by default
     + via_cost(type, span)        // per via type; micro/blind cost from the stackup
     + present_conflict(owner)     // only when rip-up is allowed: crossing foreign copper
     + learned_penalty(cell)       // targeted history from failure records (doc 06 §3.2)
```

All costs are integer fixed-point (int64), so A* is exact and GPU/CPU agree bit for bit.

### 5.2 Search

- **Bidirectional A*** with the **GPU cost-to-go field** as the heuristic when the window is large:
  the GPU computes an exact lower-bound distance field from the target (multi-layer, via-aware, ignoring
  rippable copper) by parallel Bellman-Ford/sweeps over the window. The field is an admissible
  heuristic that is far tighter than octile distance, so A* expands little beyond the optimal path.
  Small windows use the octile + via lookahead table (VPR map lookahead).
- **Multiple non-dominated labels** per (cell, direction) where the bend cost makes arrival direction
  matter (state = cell × incoming direction × layer).
- **Priority queue**: radix heap (monotone integer keys) — O(1) amortised push, cheap pops.
- **Visited sets**: generation-stamped dense arrays per window (no clearing cost between searches).

### 5.3 Parallelism

Connections whose search windows do not intersect are routed in parallel on the CPU pool; the
scheduler picks windows in a deterministic order. Each search writes into a private transaction; the
results commit in id order.

### 5.4 Insertion

Lattice path → octilinear segments (merge collinear runs) → snap to pad access points → exact clearance
check (both sides of every new pair) → transaction commit. Track widths: net-class width; neckdown only
inside pad escape regions and **never below the board minimum or the narrowest declared width**.

## 6. The escalation ladder (per connection)

Each rung is tried only if the failure memory does not already hold a nogood for this connection's
current region signature at this rung (doc 06 §3.3).

| Rung | Attempt | Optimality | On failure, record |
|---|---|---|---|
| R0 | A* in the global corridor, no rip-up | Optimal in corridor | blocking objects on the frontier boundary |
| R1 | A* in the bounding box ×3 (grown on contact), no rip-up | Optimal in box | same, plus closest approach |
| R2 | Negotiated rip-up search: foreign unfixed copper is crossable at `present_conflict` cost; victims rerouted (clean-sheet §5.6 step 2) | Optimal for the cost | victim set, victims that failed |
| R3 | Repair window: rip everything foreign in bbox + 4 / + 12 pitches; reroute under several orders in sibling transactions | — | orders tried, residual conflicts |
| R4 | **Exact window solve**: multi-commodity flow ILP on the window lattice at 2× coarser pitch (CP-SAT), with boundary terminals fixed | **Proved feasible or infeasible** | infeasibility core: the minimal set of nets whose boundary terminals conflict |
| R5 | Trial ordering of the remaining connections (B-Escape): commit the one that traps the fewest others | — | trap counts |
| R6 | Cut-capacity proof (Maley): find the over-full cut on every layer | Proof | cut geometry + deficit → **placement ECO request** (doc 04 §4) |
| R7 | Mark placement-limited (if ECO is not allowed or failed) and report | — | final reason |

The ladder is **per connection but with memory**: a connection that failed R0–R2 on the last iteration
starts at R2 next time unless the region signature changed.

## 7. Negotiated repair

As clean-sheet §5.5 (aggressor/victim queue, shifted clip windows, reroute caps, failure predictor),
with the DRC markers coming from the own DRC (doc 03 §6) after each batch. History updates go to the
shared history map *and* the failure memory's conflict graph.

## 8. Cleanup

As clean-sheet §5.7: pull-tight, via minimisation by layer reassignment, 45° smoothing, corner reduction,
optional arcs. Each pass is a transaction with work budgets. Also: **teardrops** only if the project enables
them (KiCad 8+ generates teardrops itself; TraceMaker leaves them to KiCad by default).

## 9. Rules covered (phased)

| Phase | Rules |
|---|---|
| 1 | Clearance (all object pairs incl. copper text/graphics), track width, via size/drill/annular ring, hole-to-hole, hole clearance, edge clearance, keepouts and rule areas, net-class rules, `.kicad_dru` clearance/width conditions on net class, layer and area; `disallow`, `physical_hole_clearance` and `physical_clearance` (§27) |
| 2 | Zone connections (thermal reliefs to planes), solder-mask bridge awareness, blind/buried/micro vias |
| 3 | Differential pairs (coupled routing as a single "pair" object in search: §15), length and skew targets (meander tuning in cleanup), max uncoupled length (`diff_pair_uncoupled`) |

## 10. Considered and not chosen as the core

| Approach | Why not the core | Role |
|---|---|---|
| Manhattan lattice PathFinder on GPU (OrthoRoute) | Poor clean pass on mixed boards | GPU global routing borrows the negotiation idea only |
| Pure RL routers (DeepPCB, DreamerV3+FR, PCBWorld baselines) | Commercial or wrapper-based; behaviour not provable; heavy training | Learned *net ordering* and *strategy selection* later (doc 06 tier 3) |
| Gridless "radar scan" (3D LineExplore, 2026) | No public code; promising results | Possible future portfolio arm |
| Hypergraph successive approximation (tscircuit-autorouter) | Tuned for small boards | Reference for capacity-node global routing |
| Topological rubber-band routing | No mature open implementation | Future portfolio arm |

## 11. Implementation status (2026-10-02)

| Part | Status | Where |
|---|---|---|
| Octilinear lattice A* (pitch (width + clearance) / 6, 25–100 µm), optional 9-state bend tracking | Done | `route/router.cpp` (`search`) |
| Exact legality from the DRC rule engine; per-class fixed-obstacle code caches; separate routed-copper index; near-routed count raster to skip far queries | Done | `route/obstacles.cpp`, `router.cpp` |
| Exact verification of every segment and via before commit | Done | `commit` |
| Escape stubs off the lattice for fine-pitch pads; pad legs dropped when the track already ends on the pad | Done | `pad_cells`, `commit` |
| Escalation: forced escapes, neck-down to the board minimum width, negotiation | Done | `run` |
| Boxed-in detection at the source (open list exhausted) and at the target (short reverse probe) | Done | `search_and_commit_inner` |
| Zone (plane) targets; MST connection planning over existing copper clusters | Done | `plan`, `search` |
| Plane-aware routing of all-SMD boards: soft zone fills, untouched planes as via targets, vias kept off small pads, via in pad for inner balls, first nets (2026-10-07) | Done, opt-in (D65–D69). See §26 | `obstacles.cpp`, `plan`, `pad_cells`, `search`, `commit` |
| GPU cost-to-go fields as the heuristic (never used to prune) | Done | `gpu/field_cuda.cu`, `build_field` |
| Portfolio of 8 variants on a thread pool, early stop when one is complete (wall-clock mode), 2x pitch for two variants on large boards; with `--work` all 8 run at any `--threads` and the winner is chosen by a total order ending in the variant index, so the output is bit-identical across thread counts (D47) | Done | `route_portfolio` |
| Global routing (CPU): tile graph (8 pitches), cut-based edge capacities, via capacity per tile, net-shared edges, integer costs, negotiated congestion; selectable via `--router-mode=global\|global-confine\|global-congestion` (legacy `--global`, `--global-confine`, `--global-congestion`) with `global_plan` telemetry | Built, off by default (`--router-mode=astar`): measured on hard boards and `quick`, corridors cost completion and the map is neutral (§13, §16, §19). No GPU version: routing the tile graph takes 0.02–0.5 s | `route/global_router.cpp` |
| Clean-up (section 8): via-saving re-routes, region rip-up around vias, path smoothing | Done | `optimize_vias`, `lns_vias`, `smooth_paths` |
| Escape planning (section 3), version 1 (M9, 2026-10-04) | Partly done: escape corridors (opt-in), feasibility analysis, via neck-down, dead pins. Version 2 (2026-10-05): min-cost-flow channel and layer assignment for deep arrays, opt-in (`--escape-flow`), measured below version 1. Not built: NC fallback, escape templates. See §12, §14 | `route/escape.{hpp,cpp}`, `router.cpp` |
| Differential pairs (version 2, M12): coupled pair search with coupled vias, breakout/fan-in legs, re-coupling after rip-up, enclosed-pin check; length tuning (custom `length` rules) and skew tuning (custom `skew` rules, `--pair-skew-mm`) | Done, opt-in (`--diff-pairs`, D50). Not built: pair twists, pairs ending on routed copper, pair-aware global routing. See §15 | `route/router.cpp` (`route_pair`, `tune_skew`), `route/diff_pair.{hpp,cpp}` |
| Buses (2026-10-11): groups by `--bus NAME=PATTERN` or detection (`--buses`), lanes routed one after the other along the neighbour on the same layers, nets outside do not rip them, skew matching by meanders from a custom `skew` rule or `--bus-skew-mm`; `tracemaker buses` measures | Done, opt-in (D91). See §38 | `route/bus.cpp`, `order_buses`, `route_bus_lane`, `tune_bus_skew` |

## 12. Escape planning, version 1 (M9, 2026-10-04)

**What failed.** On the 17 PCBench boards with BGAs and other dense packages (`bga-base`, 41 % clean), most
unrouted connections were pins reported "boxed in". Two different causes hide behind that word:

1. *Infeasible under the fixture's rules.* PCBench ships boards without their `.kicad_pro`, so KiCad's defaults
   apply (track 0.25 mm, clearance 0.2 mm, via 0.8/0.4 mm), and old boards keep a large `pad_to_mask_clearance`
   with untented vias. The designers' own routed boards (`raw.kicad_pcb`) fail KiCad's DRC under these rules by
   hundreds of errors on OtterCast (clearance, track width, via diameter) and decelerator4030 (clearance). No
   router can route those pins cleanly; Freerouting fails the same boards.
2. *Feasible but taken.* On large boards (logicbone: 1,188 connections, 0.035 mm lattice) the strict first pass
   alone uses the whole 120 s budget; pins whose escape channel another net took first stay boxed in because
   negotiation never starts.

**What was built.**

| Part | What | Result |
|---|---|---|
| Escape corridors (`--escape-plan`; on in two of the eight portfolio variants, D33) | Dense packages (≥ 8 copper pads, pin pitch ≤ 1.3 mm): perimeter pins get a corridor straight out of the package (2 mm past the pad edge; 0.5 / 1 / 2 / 3 mm gave logicbone 961 / 964 / 968 / 977 and decelerator 449 / 479 / 491 / 490 at a fixed budget); inner SMD balls get a dog-bone corridor to the diagonal via site pointing away from the package centre, reserved only where that net's via fits. Band ≤ ½ pitch (≤ 0.35 pitch for dog-bones) so neighbouring corridors never overlap. Other nets may not enter a corridor in strict searches and pay 2× the crossing cost in negotiated ones; a corridor is released when its pin is connected and planned again on every restart. Reservations only remove options, so they cannot create violations | logicbone (one variant, 160 M expansions): 938 → 964 routed, boxed-in 152 → 116; decelerator (200 M): 446 → 454. All 8 variants on, 120 s: BGA set 6,916 → 6,947 routed, tier B 5,163 → 5,171, tier C 9,521 → 9,514, tier A unchanged (100 %), clean pass unchanged everywhere, no added errors. As a portfolio arm (2 of 8 variants): tier B 5,166, tier C 9,526, clean pass unchanged |
| Via neck-down rung | When the class via does not fit, the escalation rung (with the track neck-down) uses the smallest via the board minimums allow (KiCad checks vias against those, not the net class), drill ≥ 0.2 mm | d20_tri (80 M): 164 → 188 routed; OtterCast (60 M): 160 → 177; both with 0 added KiCad DRC errors |
| Dead pins | A connection still boxed in by a negotiated search (which may cross all routed copper) at the neck-down width, neck-down via and with off-lattice escapes is enclosed by fixed copper: it is not retried in later passes or restarts and is reported as such | Same results at a fixed budget (retrying a sealed pocket is cheap); clearer failure reasons |
| Feasibility analysis (`tracemaker escape <board> [--json]`) | Per dense package: breadth-first search from each pin over a 0.04 mm lattice of the package area, fixed copper only, at the neck-down width and via; a pin escapes when it gets 0.5 mm outside the package. Dead pins are explained ("no channel at W mm and no via site within reach", "only the solder-mask rule blocks via sites: untented vias") with a hint (tent vias / reduce `pad_to_mask_clearance`) | 0.1–2 s per board. Across all 1,157 PCBench boards: 708 have dense packages, 42 have pins that cannot escape even with the neck-down via (789 of 46,628 pins; tiers B 2/45, C 4/39: OtterCast, PCIE-to-MXM, sbc, zx-sizif, memsarray, a motor board). sbc: 22 DRAM balls blocked only by the mask rule. `bench/run.py` records `dead_pins` per board and `clean_pass_feasible`; `bench/feasibility.py` splits finished runs (BGA set: 41.2 % clean, 46.7 % on its 15 feasible boards) |

**Tried and dropped.** Routing connections that touch dense-package pins first (then shortest first) in the
strict pass: logicbone 964 → 750, decelerator 479 → 431 (one variant, same budget) — the many short connections
finish first under shortest-first. Second-ring channel corridors: mixed (logicbone 964 → 954, decelerator
479 → 484), kept behind `--escape-second-ring`.

**What limits the feasible large boards now.** logicbone (all 908 dense-package pins can escape) routes 999 of
1,188 connections in 120 s and only 1,005 in 600 s: in 600 s each variant completes just two passes (the negotiated
pass on a 2,754 × 1,847 × 2 lattice at 0.035 mm takes the rest), and the remaining failures are mostly nogood skips
and windows without a path. That is negotiation speed on large lattices (global routing, M6), not escape.

**Not built yet (rest of M9).** ~~Min-cost-flow channel assignment for arrays deeper than two rings (Yan & Wong),
layer assignment per ring~~ (built 2026-10-05, opt-in, §14), escape templates in the knowledge base (doc 06 T3), and completion over escapable
connections (the benchmark now reports a feasible clean pass per board, not per connection).

## 13. Global router v2, first steps (M6, 2026-10-05)

**Where the time goes on a large board.** logicbone, one variant, 160 M expansions: 938 connections routed in one
pass; the 253 failed searches used 124 M expansions (76 %), the 938 successful ones 39 M. Failed strict searches
flood their whole window before giving up, and negotiation (where they would be fixed) never starts.

**Corridor confinement (built, off: `--global-confine`, `--global-corridor-only`).** The global result now keeps
each corridor's tile bounding box. With confinement, a connection's first search runs in a window cropped to that
box with cells outside the corridor blocked; with `--global-corridor-only`, a non-negotiated search that fails in its
corridor goes straight to negotiation instead of trying the wide windows (capped at 200 k expansions).
10 hard boards (`bench/m6_bench.py`: logicbone, decelerator, EEZ, sbc, LimeSDR and five tier D boards), one variant,
100 M expansions each, total connections routed:

| No global routing | v1 (soft corridor cost) | + confinement | + corridor-only |
|---|---|---|---|
| **8,285** | 8,092 | 7,936 | 7,568 |

Every global variant is worse: the coarse corridors (tile capacities from free boundary samples, two-pin
connections, no pin-escape or via demand) are worse guides than the detailed router's own A* with the GPU
cost-to-go field, and confining searches to them costs completion. Deferring to negotiation is worse still at a
fixed budget, because negotiated searches cost about twice as much per connection (rip-ups). Corridors will only
help once the global plan models pin access, via demand and multi-pin topology well enough to be trusted; until then
the throughput problem is attacked in the detailed router.

**Search cap.** Failed searches stop at `max_expansions` (3 M). One variant, fixed budget, the same 10 boards:
3 M / 2 M / 1 M / 750 k / 500 k routed 8,285 / 8,309 / 8,381 / 8,371 / 8,363. The KiCad-judged tiers with the real
setup (8 variants, 120 s) did not confirm it: tier B 5,167 → 5,161 routed (67.5 % clean both), tier C 9,523 → 9,512
and 63.3 % → 60.0 % clean (two boards lost, one gained). The default stays 3 M; fixed-budget single-variant gains
must be checked on the tiers before they become defaults.

**Reachability pre-check (on: `--reach-check 1`).** Before a strict search that is likely to fail (a retry with a
larger window, or a connection that has failed before), a flood fill over the same lattice and the same legality
tests (`cell_cost`, `via_cost_at`; any layer change where blind/buried vias are allowed) but with no bend states,
turn limits or costs. It admits every path the A* could find, so "no path" is exact: the A* and its cost-to-go field
are skipped and the miss is classed as window (the flood touched the window edge) or enclosed. Each lattice point
is visited once (versus up to nine heap-ordered states), the legality cache it fills is reused by the A* when a path
exists, and visits count as work units so `--work` runs stay deterministic. `--reach-verify` runs the A* anyway after
every "no path" and counts paths it finds (integration test `reach_verify`: 0 mismatches on sbc). The same 10 boards,
one variant, 100 M expansions: off / likely failures / every strict search routed 8,285 / **8,332** / 8,336; mode 1
is better or equal on every board, mode 2 swings both ways (logicbone +45, Aleste −30). Checking every strict search
on sbc proves 72 of 102 failed searches unreachable and cuts failed-search expansions from 23.9 M to 0.4 M, but the
flood on the searches that succeed costs as much again. KiCad-judged tiers (8 variants, 120 s): tier B 5,167 → 5,165
routed, tier C 9,523 → 9,523, tier D 16,626 → 16,628, tier A 2,637 → 2,637; clean pass unchanged (100 %, 67.5 %,
63.3 %, 50 %). Neutral within wall-clock noise at 120 s with 8 variants; kept on because it is exact and wins at fixed
budgets on the largest boards.

**Next.** Reusing a failed search's explored region for the next window was not built: the pre-check already makes
the hopeless retries cheap, and the retries that do find a path need a full A* in the larger window anyway (the
smaller window's g-values are not optimal in the larger one). Still open: making the global plan trustworthy (pin access and via
demand in the tile capacities, multi-pin Steiner topology) before it guides anything.

## 14. Escape planning, version 2: min-cost-flow channels and layers (M9, 2026-10-05)

**Formulation** (`route/escape_flow.{hpp,cpp}`, `--escape-flow`, off by default; D49). Only *deep arrays* are
planned this way: SMD pads of one footprint on a square grid (≥ 80 % of the balls within pitch/8 of one grid,
which tolerates a few test or mounting pads; ≥ 5 × 5 points, ≥ 30 % populated, pads larger than the pitch left
to the fixed-copper checks) with a pin to route in the third ring or deeper. Every other dense package keeps
version 1's corridors (§12), so with no deep array the plan is version 1's exactly.

1. *Pad layer* (Yan & Wong, DAC 2009, network-flow escape model with diagonal capacities). Nodes are the square
   gaps between four balls (split into in/out with the gap's capacity), arcs join neighbouring gaps through the
   channel between two balls. Channel capacity = how many tracks fit: k tracks need k·w + (k + 1)·s of free
   gap, w and s the most common class width and clearance among the array's pins (ties: the smaller), gap =
   pitch minus the two pad half-extents across the channel. Gap capacity = the same count across the narrower
   diagonal (√2·pitch, integer square root, minus both pads' diagonal radii); every track turning in or crossing
   a gap passes a diagonal, and taking the narrower one for all is conservative. A missing ball counts as a point
   obstacle. Each channel midpoint and gap centre is also checked against fixed copper with the router's own
   legality test (`fixed_code` at the planning width) and gets capacity 0 if blocked (thermal pads, planes,
   keep-outs). Every ball to route is a unit source joined to its four gaps; gaps outside the array are the sink.
   Min-cost max flow by successive shortest paths (Dijkstra on reduced costs; integer costs 7 per half
   diagonal, 10 per channel step, 5 straight out of a perimeter ball), so as many balls as possible escape
   without a via, by the shortest channel sequences.
2. *Via sites* (dog-bones): the balls left get one of their four interstitial sites by a second min-cost flow
   (one via per site; only sites no pad-layer escape crosses, where the via clears the four balls by the
   clearance and that net's via passes the fixed-copper check; cost 0 for the site pointing away from the
   package centre, 1 sideways, 2 inwards).
3. *Further layers*, nearest to the pad layer first (the layer-by-layer assignment of Ozdal & Wong, TCAD 2006,
   and Lin et al., DAC 2021): the same flow model on a grid shifted by half a pitch, where the obstacles are the
   planned vias (all of them: through vias) and the nodes are the gaps between via sites. Balls that escape there
   are assigned that layer; the others try the next layer.

Flow paths are decomposed in source order with arcs in fixed order; escapes sharing a channel are placed side by
side at the track pitch around the centre of the free gap. The corridor of a pin is its dog-bone (if any) plus the
channel polyline (gap centres and channel points) on its layer, extended 2 mm past the array, reserved exactly as
version 1's (blocked for other nets in strict searches, 2× crossing cost in negotiated ones, released when the
pin connects, re-planned on restarts). Reservations only remove options; every commit is still checked exactly.
`tracemaker escape <board> --flow` prints the assignment per ring (pad layer / via + other layer / via only /
none) and per layer; `route --escape-report` reports per ring how many deep-array pins were connected.

**What the plan finds on the BGA set** (`escape --flow`, the boards' own rules): 8 of the 17 boards have no
deep array (LimeSDR_Sony's BGA-named part is too small to be one; EEZ, d20, VESC, red-scout have none); OtterCast's array
has no channel and no via site under the fixture rules (rings 2–6: 0 of 42 balls); PocketBone (×3) and
DoroidOscillo escape every ball on the pad layer; decelerator needs vias from ring 2; logicbone (2 layers) puts
rings 1–2 and 62 of 92 ring-3 balls on F.Cu and 74 on B.Cu, but 130 balls of rings 3–10 get a via site with no
room left on B.Cu between the vias; sbc and Own-Mailbox's DRAM have no via site for most inner balls (the
solder-mask rule, §12).

**Evaluation** (one variant, `--work N --variants 1 --threads 1 --no-gpu`, routed connections; rings =
connected/pins of rings 1, 2, 3 of the deep arrays):

| Board (budget) | Off | Version 1 (`--escape-plan`) | Version 2 (`--escape-flow`) |
|---|---|---|---|
| logicbone (160 M) | 907 (68/124, 60/114, 25/92) | **931** (71, 62, 25) | 916 (66, 56, 26) |
| decelerator4030 (200 M) | 444 (9/44, 2/32, 1/16) | **462** (10, 1, 2) | 448 (8, 2, 1) |
| sbc (60 M) | 333 (34/64, 14/55, 11/42) | **345** (40, 17, 17) | 340 (40, 16, 13) |
| DoroidOscillo (40 M) | 264 (11/18, 9/14, 4/11) | 265 (12, 9, 4) | **271** (14, 10, 5) |
| Own-Mailbox pierre (40 M) | 363 (27/33, 20/31, 9/21) | **364** (28, 20, 11) | 361 (29, 21, 6) |
| PocketBone (40 M) | 199 (28/30, 20/20, 17/17) | **202** (30, 20, 17) | 200 (29, 20, 16) |
| OtterCast (60 M) | **177** | 167 | 167 (same plan as version 1: no flow escapes) |
| **Total** | 2,687 | **2,736** | 2,703 |

Version 2 beats routing without a plan (+16) but loses to version 1 (−33) on these boards; it wins only on
DoroidOscillo, the one array whose every ball can leave on the pad layer through planned channels. Narrower bands
so perimeter corridors and channel exits never overlap (0.24 and 0.15 pitch) did not change the picture
(logicbone 908 / 917, decelerator 452 / 468, sbc 343, pierre 363). KiCad DRC of the version-2 outputs of
DoroidOscillo, logicbone and PocketBone: 0 added errors. Planning takes milliseconds (it runs again on every
restart).

**Why it does not help yet.** The corridors through the array are long, and reserving them (and their 2 mm
extensions between the perimeter corridors) takes room the perimeter pins' own routes need outside the package:
on logicbone rings 1–2 lose 11 connections while ring 3 gains 1. The router's own A* already finds the channel
an inner ball needs once the perimeter fan-out is in place, so a reservation helps most where it protects a
short, contested exit (version 1's perimeter corridors and dog-bones). The flow plan is kept, opt-in, as the
routability analysis it is (which balls can leave on which layer under the board's rules) and as the starting
point for the next steps: plan-guided rather than reserved corridors (a cost bonus instead of blocking others),
reserving only the inner rings' channels, and an NC fallback on the escape graph for the balls the flow leaves.

## 15. Differential pairs, version 2 (M12, 2026-10-05)

**Before.** `--diff-pairs` (v1) searched the pair's centreline on one layer with a disk wide enough for both tracks,
offset it into two tracks and only then tried straight or dog-leg legs to the pads. On the USB hub and similar boards
it coupled nothing: the legs failed, halves that had to change layer could not, and whatever was coupled was later
ripped by negotiation and re-routed as single tracks.

**What was built** (off by default: `--diff-pairs` for KiCad's pairs by name, `RouterOptions::pair_nets` for pairs
named otherwise, e.g. USB DP/DM from `--component-rules soft`; D50).

| Part | What |
|---|---|
| Pair rule (`route/diff_pair.cpp`, `pair_rule`) | Width and gap, highest source first: a custom rule's `diff_pair_gap` (opt, else min); the net class's diff-pair width, gap and via gap when the project sets them; else the class width and the clearance KiCad requires between the halves (relaxed to the class diff-pair gap only for pairs KiCad recognises by name, as its DRC does). Never below the board minimums. `diff_pair_uncoupled` (max) limits the legs. Offsets carry a 1 µm rounding margin per side, so the gap comes out 2 µm wide of the rule. Coupled vias sit side by side at the via gap (and the mask web of untented vias) |
| Coupled search (`route_pair`) | A* over (layer, lattice point, direction, which half is on the left). Moves: one straight lattice step; a 45° turn followed by K straight steps, K·pitch ≥ 2·offset·tan 22.5° + width so the inner track's miter never folds back; a coupled via pair (both halves jog out at 45° to the via spacing, change layer side by side, jog back; MV steps). Each move is checked exactly (`segment_state`, `via_state` against fixed and routed copper) on both offset tracks, so the coupled section keeps its gap by construction. Cost: length + K·pitch per turn + two vias; heuristic 2 × straight-line distance to the end pads plus a via pair while off the end pads' layers (weighted: legal, not optimal). Budget 600 states per lattice step of the pair's length (40 k–250 k). Work is the states closed plus every exact leg check of a start or goal candidate, legal or not, charged to the router's total every 64 steps, when the work budget and the time limit are also checked, so an attempt whose candidates all fail ends on either (§30, D77) |
| Breakout and fan-in | Start candidates: every lattice point within R of the start pads' midpoint (0.3 × the pair's length, at least 1.5 × the pads' distance, 0.6–2.5 mm; `--pair-leg-mm`, `--pair-retry-leg-mm` and `--pair-pad-exits`, §77), 8 directions, sides by the shorter legs. Legs: straight, the two octilinear dog-legs, or the same to a point behind the end of the coupled section followed by a straight entry; at the pair width, then the neck-down width; checked exactly, against each other and against the other half's first straight run, when the A* pops the candidate. The pads must lie behind the start (ahead of the end), so legs never double back along the pair. Legs cost twice the coupled length, so coupling starts as close to the pads as the board allows. Goal candidates near the end pads wait in their own queue and are checked at least every 16 expansions; the first legal one is taken |
| Commit | Both halves are built from corners only (a node's own offset point would fold an inner miter back), collinear runs merged, checked against each other geometrically, then exactly: each half against the board, the first committed, the second checked against it too, otherwise the first is taken back. Up to four finished candidates per search |
| Enclosed pins | A pin of another net between the two pins of an end (the ground pin between P and N on HDMI parts) is tested with a short strict search before and after the pair; a pair that boxes in a pin that could escape before is taken back |
| Negotiation and clean-up | A coupled half ripped by negotiation takes its partner with it, and the pair is tried coupled again (twice at most) before single routing. In the clean-up, pairs that ended up routed singly are lifted and routed coupled; on failure their old copper is restored exactly, so completion is unchanged. Via optimisation, smoothing and LNS leave coupled connections alone (`--protect-coupled` keeps negotiation off coupled halves; the re-coupling has an allowance past the budget, `--recouple-work`, §77) |
| Skew | `--pair-skew-mm X` (or a KiCad custom `skew` rule) meanders the shorter half in the clean-up with the length-tuning code until the halves differ by at most X/2 (meanders go to the free side) |
| Measurement | `tracemaker pairs <board> [--pair A,B] [--json]`: per pair the track length, the coupled share (20 µm samples beside a parallel track of the other half on the same layer within gap + max(gap/4, 50 µm)), the gap kept (median, minimum), skew and vias. `tracemaker route` prints the same for the pairs it routed; `bench/pair_eval.py` routes boards off/on at a fixed budget and judges both with KiCad |

**Results.** 18 PCBench boards with differential pairs by name (USB, Ethernet, HDMI/TMDS, DisplayPort lanes, PCIe,
MDI), one variant, `--work 30000000`, KiCad 10 DRC (`bench/pair_eval.py`):

| Board | Pairs | Coupled share per pair (on) | Gap kept (target) | Skew median off → on | Routed off → on | KiCad added errors off → on |
|---|---|---|---|---|---|---|
| 4-port-usb-hub_4port-usb-hub | 5 | 94 93 84 93 92 | 0.202 (0.200) | 5.82 → 1.06 | 113 → 113 / 113 | 0 → 0 |
| PmodHDMIIn_PmodHDMIIn | 4 | 55 8 41 56 | 0.152 (0.150) | 12.01 → 9.66 | 113 → 112 / 116 | 0 → 0 |
| kitspace_USBee32-S2 | 1 | 70 | 0.202 (0.200) | 1.33 → 0.74 | 159 → 159 / 159 | 0 → 0 |
| EtherCAT_shield_v1_EtherCAT_shield_v1 | 4 | 80 19 78 22 | 0.202 (0.200) | 3.63 → 2.96 | 226 → 230 / 272 | 0 → 0 |
| Omega2-mini-dock_Omega2 mini-dock | 3 | 4 53 39 | 0.202 (0.200) | 0.22 → 0.20 | 76 → 76 / 76 | 0 → 0 |
| USB-Adapter_USB Adapter | 1 | 0 | – (0.150) | 2.42 → 2.42 | 42 → 42 / 42 | 0 → 0 |
| USBtin_USBtin | 1 | 84 | 0.202 (0.200) | 5.55 → 0.88 | 54 → 54 / 54 | 0 → 0 |
| android_debug_cable_android_debug_cable | 1 | 10 | 0.250 (0.200) | 6.40 → 6.40 | 32 → 32 / 32 | 0 → 0 |
| Own-Mailbox-Hardware_eth | 2 | 69 84 | 0.182 (0.180) | 0.00 → 1.38 | 176 → 180 / 294 | 0 → 0 |
| kitspace_OtterPillG | 1 | 0 | – (0.157) | 8.71 → 1.61 | 104 → 103 / 109 | 0 → 0 |
| kitspace_USB-LED-Otter | 1 | 0 | – (0.200) | 0.00 → 0.00 | 33 → 33 / 39 | 0 → 0 |
| ULPI-Pmod_ULPI-Pmod | 1 | 0 | – (0.200) | 0.33 → 0.33 | 54 → 54 / 62 | 0 → 0 |
| edid-injector_edid-injector | 5 | 88 88 88 88 75 | 0.154 (0.152) | 1.09 → 0.03 | 112 → 112 / 112 | 0 → 0 |
| RaspberryPi-PoE_PoELLi_PI | 7 | 0 24 74 55 0 0 0 | 0.201 (0.199) | 3.26 → 2.64 | 84 → 84 / 84 | 27 → 28 |
| kitspace_stack-light | 5 | 0 0 31 48 85 | 0.155 (0.153) | 5.19 → 6.50 | 301 → 303 / 306 | 0 → 0 |
| kitspace_CH330 | 1 | 0 | – (0.200) | 0.00 → 0.00 | 22 → 22 / 24 | 0 → 0 |
| HY-AI7688H-RevA_HY-AI7688H | 8 | 57 82 76 85 91 71 71 68 | 0.252 (0.250) | 2.01 → 1.32 | 375 → 375 / 375 | 0 → 0 |
| kitspace_USB-C-Screen-Adapter-LDR6023SS | 8 | 91 63 51 87 66 0 0 0 | 0.202 (0.200) | 0.44 → 0.22 | 125 → 126 / 134 | 0 → 0 |

59 pairs (some are not signal pairs: KiCad's naming also pairs `POE_V1+/-` or `AG_IN_+/-`). Coupled share ≥ 80 % on
18, ≥ 50 % on 35, some coupling on 45; median 57 %. Where coupled, the gap is the rule's gap plus the 2 µm rounding
margin everywhere. Intra-pair skew (track length) fell on most boards without any tuning (hub median 5.8 → 1.1 mm); with
`--pair-skew-mm 0.5` the hub's five pairs end at 0.07–0.26 mm, still 82–92 % coupled and KiCad-clean. Completion
with pairs on is equal on 11 boards, higher on 5 and lower by one connection on 2 (PmodHDMIIn 113 → 112,
OtterPillG 104 → 103); at a fixed budget single connections swing both ways with any change (PmodHDMIIn off routes
105 / 106 / 113 at 20 / 25 / 35 M, on 105 / 107 / 112; OtterPillG off 104 / 104 / 108 at 25 / 30 / 35 M): 2,201 → 2,210
routed in all. KiCad finds no error on routed copper with pairs on except on RaspberryPi-PoE, which has 27 with pairs
off as well: all are clearance to graphics on the Margin layer, which KiCad treats as board edge and the router's
obstacle model does not read (one more of them lies on a pair track). Pairs left uncoupled: the halves would have to
swap sides between the ends (ULPI-Pmod, android_debug_cable: the pin order is mirrored), a pair that changes layer
from a bottom-side connector (CH330, USB-LED-Otter) found no via site, short pairs under 1.5 mm (USB-Adapter), and
pairs ripped by negotiation that could not be coupled again in the clean-up. With pairs off the output is
byte-identical to the previous router (six boards checked).

**Tried and dropped.** Making coupled copper four times dearer to cross in negotiated searches (pairs kept their
coupling a little more often, but PmodHDMIIn routed 110 instead of 112 of 116); holding back a tenth of the work
budget for the clean-up re-coupling (removed without a separate measurement: on a board that uses its whole budget the tenth
is taken from routing, which matters more there than coupling); refusing every pair with a pin between its pins (safe, but HDMI connectors whose
ground pins escape on their own lost 88 % coupling for nothing; the before/after test replaced it).

**Not built** (twists and per-pair skew limits were added on 2026-10-06, §24). Pairs whose pin order is mirrored between the ends need a twist (one half crosses the other through a
via): such pairs (ULPI-Pmod, android_debug_cable) were routed singly. A pair ends on pads only, so a pair joining copper
already routed for its nets (a T at an AC-coupling capacitor or termination) often fails its goal legs. No pair-aware
global routing; no rounded or arc corners; skew in picoseconds needs the stackup (doc 15 §5.3); tuning meanders on
one half reduce coupling locally (both halves meandering together is not built); per-pair skew limits from the
component-rule catalogue are not wired (one global `--pair-skew-mm`).

## 16. Global congestion map (M6, 2026-10-06)

**Why the boards fail.** Unrouted connections of the non-clean boards in the last full tier run (`reach1`, 8 variants,
120 s): of about 960 on tiers B–D, roughly 600 are pins boxed in by nearby copper (with or without a nogood skip), 137
are "no path in window" and 171 were never attempted before the time limit; the last two kinds sit on a few large
tier D boards (Aleste alone has 204 unrouted). The nearly clean boards, which decide the clean pass, are almost all
boxed-in pins. Global routing addresses the second group only.

**What was built** (off: `--global-congestion`, `--global-congestion-from`, `--global-congestion-pen`). The output §4
names and v1 never had: the global plan as a map. `GlobalResult::util` holds, per tile and layer, the planned tracks
through the tile's four boundaries in eighths of their capacity (integers). The detailed router adds
`(util − from) × pen` pitches per lattice step in tiles above the threshold, except within one tile of the
connection's own ends. No corridors are used.

**Capacity from cuts, not the boundary.** v1 sampled only the shared boundary of two tiles. On through-hole boards
that line often falls between pin rows, so the plan saw almost no congestion (Aleste: 1.7 % of tiles at or above
6/8). Capacity is now the narrowest of eight cut lines between the two tile centres, and a free run of *n* samples
holds 1 + (n − 1) · step / pitch tracks. Set-up rises from about 0.2 s to 1–1.7 s on the large boards. Aleste then
has 4.3 % of tiles at or above 6/8, logicbone 4.7 %, P8000 1.5 %, sbc 1.5 %.

**Result.** 18 hard boards (the 10 of §13 plus LFK78, TCKB, P8000, dorkyboard, m2fc, prog_rig, V2X, DronPi), one
variant, 100 M expansions, total connections routed:

| No global routing | Map, from 6, pen 0.5 | Map, from 4, pen 0.5 | Map, from 4, pen 1.5 | v1 corridors (`--global`), new capacities |
|---|---|---|---|---|
| 13,285 | 13,293 | 13,294 | 13,289 | 12,933 |

The map is within noise of the baseline (per board −7 to +4) and corridors stay worse. With honest capacities these
boards are not congested at tile scale: the failures are local pin access, which a 2–5 mm tile cannot see. The
option stays off (D53). The remaining M6 global-routing items (Steiner topology, via capacity, the GPU pattern and
maze port) refine a plan that has no congestion to resolve on this benchmark, so they are deferred until a board set
shows tile-scale overflow; the next lever for clean pass is pin access in the detailed router.

## 17. The last few connections: failure reasons, group re-route, planning by copper distance (2026-10-06)

**Failure reasons were stale.** The unrouted list is taken from the best state, but each reason was read at the end
of the run, after later restarts had overwritten it. Reasons are now saved with the best state; a ripped connection
says which net ripped it, and the last escalation rung (negotiated, with escapes and neck-down) records its reason.
The split in §16 ("roughly 600 boxed in") was made from the stale reasons and is unreliable in its detail. With
correct reasons, nine nearly clean boards (8 variants, 60 M expansions): on five the last one to five connections
are "ripped up by X and not routed again" or "would rip a connection already ripped too often"; ErgoDone has two
pins sealed by fixed copper; teensy-fx and dorkyboard are boxed in before negotiation.

**Group re-route (escalation rung R4, tried and removed).** For each open connection after a restart's passes: lift
the connections that ripped it and those with copper within 2 mm of its pads (five in all at most), route the group
strictly in every order (up to 48, 300 k expansions per search), restore the lifted copper if no order routes all.
Eight nearly clean boards, 8 variants, 60 M expansions: the final routed count was the same on every board (it
closed up to ten connections in intermediate states, never in a state better than the best). 24 boards, one variant:
identical to the baseline on all. The code was removed. On serial_gw the cause is visible in the geometry: IC1 is a
QFN at 0.5 mm pitch whose centre pad has no net, pins 3–6 are GND, +5V, GND, +5V, and with KiCad's default 0.25 mm
track and 0.2 mm clearance the pins can only leave outwards, so the two connections must cross through vias in a
fan-out with no room for them. Ordering cannot fix that.

**Planning by copper distance (on: `--plan-gap`, `--no-plan-gap` for the old behaviour; D54).** The spanning tree of
each net (§11, `plan`) weighed a pad pair by the distance between pad centres. It now uses the gap between the pads'
copper (bisection on the exact `closer_than` predicate, to 1/4096 of the centre distance; touching pads count 0),
with the centre distance as tie-break, and skips pairs that could not beat the best so far. A pin beside a large pad
of its own net (an exposed pad, a wide power pad, a connector shell) is then joined to that pad rather than to the
next pin of the row. Planning takes under 0.2 s more on the largest boards.

Runs with coupled pair routing (`--diff-pairs` or component-rule pair nets) keep centre distances. With copper
distances the `diff_pair` test (USB hub, 15 M expansions) lost pair D3: it was routed coupled, the changed plan of
the surrounding nets led negotiation to split it, and the clean-up found no coupled path again (84 % → 0 % coupled).
Pair routing stays on the plan it was tuned on until re-coupling is more robust.

| Measurement | Centre distance | Copper distance |
|---|---|---|
| 24 hard and nearly clean boards, one variant, 60 M expansions, connections routed | 11,905 | 11,986 (15 boards better, 4 worse, LeeChee +45, LimeSDR +16) |
| Tier D, 8 variants, 120 s, both run side by side (`ab-nogap-tierD`, `ab-gap-tierD`) | 16,618 routed, 12 of 22 clean | 16,622 routed, 12 of 22 clean |
| Tier B against `reach1` | 5,165 routed, 67.5 % clean | 5,166 routed, 67.5 % clean |
| Tier C against `reach1` | 9,523 routed, 63.3 % clean | 9,522 routed, 63.3 % clean |
| Tier A against `m12` | 2,637 routed, 100 % clean | 2,637 routed, 100 % clean |

No board gained KiCad errors. The gain shows at a fixed budget with one variant and not in the KiCad-judged tiers,
where the eight-variant portfolio at 120 s is neutral, as with the reachability pre-check (§13). A first tier D run
made while tiers B and C were also running read 16,576 routed; the side-by-side run shows that was machine load.
Tier D's clean pass is 12 of 22 with either planning: m2fc's last connection closes or not from run to run.

## 18. What the benchmark asks for: designers' layouts and missing pours (2026-10-06)

**The designers' own layouts under the same judge** (`bench/human_baseline.py`; `raw.kicad_pcb` of the 92 boards in
tiers B–D, KiCad DRC with the fixture's rules, errors on routed copper and unconnected items as in `bench/run.py`):

| | Boards |
|---|---|
| Designer's layout clean | 6 of 92 |
| TraceMaker non-clean boards whose designer's layout is not clean either | 33 of 34 |
| TraceMaker clean boards whose designer's layout has errors on routed copper | 52 of 58 (median 108 errors) |
| Designer used copper zones that the unrouted fixture no longer has | 82 of 92 |

PCBench ships no project files, so KiCad's default rules judge boards designed to finer ones; "the designer fails
too" is true almost everywhere and does not tell winnable boards from the rest. Only 32 of the 938 open connections
on the non-clean boards are on a net the designer poured.

**What if the poured nets were left to a pour** (hidden `--skip-net`, 34 non-clean boards, 8 variants, 60 M
expansions, the designer's zone nets skipped): 4 boards complete (serial_gw, mechkeys_58r, LeeChee, LimeSDR); open
connections 938 → 723; large drops on poncho_fpga (46 → 3), MonApollo (58 → 25), V2X (24 → 9), prog_rig (11 → 3);
no change on EtherCAT, P8000, memsarray, robomezzi. Ground and power routed as tracks take channel space on some
boards, but most of the open connections remain: the fan-outs do not fit under the default rules. Keeping or
creating pours for power nets is a possible feature; it would close a few boards, not most. (Built in 2026-10 as
`route --pour`, §53: on two layers it closes none of these boards.)

## 19. Global router v2 and the close of M6 (2026-10-06)

**Built** (`route/global_router.cpp`). On top of §16's cut capacities: connections of one net share tile edges (an
edge carries a net once, and a connection pays no congestion on an edge its net already holds, so a net's
connections merge into a tree with shared trunks: the demand side of a Steiner topology; the tree's pad pairs still
come from the detailed router's spanning tree); a via capacity per tile (free sites of the smallest class via on a
grid of via pitches, at most 8 × 8 a tile) with its own overflow and history; corridors on the layers a path uses
instead of whole via columns; integer costs (256 per tile step), ties broken by node index. Test `global_route`:
`--global` and `--global-congestion` are repeatable byte for byte.

**Result.** 18 hard boards, one variant, 100 M expansions, connections routed:

| No global routing | v2 corridors (`--global`) | + confinement | v2 congestion map |
|---|---|---|---|
| 13,305 | 12,967 | 12,735 | 13,324 |

Corridors cost completion on 15 of 18 boards (prog_rig −99, Teensy −53, Aleste −39), as in §13 and §16. The
congestion map is within noise (decelerator +15, P8000 +5, the rest equal). All global options stay off (D56).

**Why there is no GPU global router.** Routing and negotiating the tile graph takes 0.02–0.5 s per board (Aleste
0.06 s, logicbone 0.52 s, sbc 0.13 s); set-up, which samples the CPU obstacle model, takes 0.4–1.3 s. Against a
120 s routing budget there is at most half a second for a GPU port of the pattern and maze stages (GAMER, GGR) to
save, on a plan that does not help. Not built. The set-up took 135 s on LeeChee, where obstacle queries were
about 50 times slower than elsewhere: the exact inside-board test of its 572-edge outline. Fixed in §62: a `--global` run at 200 k work, one variant, took 158 s before and 7.5 s after.

**GPU DRC broad-phase: not built, the DRC fixed on the CPU instead** (D55). Profiling vme-wren (38,062 copper
items, 128 zones): the uniform grid builds in 14 ms and yields 327 k candidate pairs; of the DRC's 730 s, 395 s
tested items against every edge of each zone fill (`closer_than`, `gap`), 166 s did the same for holes, 80 s
re-evaluated `intersectsArea` for the same fills, 5 s tested fills against the board edge. `geom::PolygonIndex` now
answers any shape against a fill from the nearby edges (`shape_closer`, `shape_gap`), and the rule engine caches
area functions per fill. vme-wren 730 s → 7 s, jetson 250 s → 4 s (connectivity is now the largest part, 2.6–4.4 s);
the test suite 694 s → 334 s. The linear tests stay as the reference path (`drc --linear-zones`): reports are
byte-identical on vme-wren, jetson and six smaller zone boards (tests `drc_zone_index` and the `[geom]` equivalence
test). A broad-phase on the GPU would speed up 14 ms.

**M6 gate.** CPU and GPU give identical results for the one GPU workload routing uses (cost-to-go fields, doc 07);
time to route on dense boards came down through the fields and the reachability pre-check (§13) with no loss of
quality. Global routing did not contribute and is kept as measured, optional code.

## 20. Escalation rungs R4–R6 (M8, 2026-10-06)

**R6, cut proofs: built** (`route --cut-report`; `CutLine` in `route/global_router.hpp`). Every straight line across
the board at the capacity samples (eight per tile boundary, both axes) gets a capacity, the tracks that fit across
it on all layers past the fixed copper, and a demand, the nets that must cross it. A net counts when one of its
planned connections has its two end pads wholly on opposite sides of the line and no pad of the net lies across the
line (such a pad carries the net over without a track). Capacity is an upper bound (a narrow probe, the smallest
class pitch, free runs counted generously), demand a lower bound, so demand > capacity proves that the placement
cannot be routed whatever the router does; the line and the deficit are the request to the placer (doc 04 §4). The
first version counted nets by pad centres and "proved" MicroMaple unroutable across a line through its edge
connector's pads; the pad-box rule above removed that.

On the 92 boards of tiers B–D: no line is over-full. The tightest line carries 9 % of its capacity at the median,
12 % on the non-clean boards, 40 % at most. With §16 (tile congestion) and §19 (corridors) this is the third
measurement that says these boards are not short of space at board scale: what fails is the fan-out at a package.
The report is therefore off by default and costs the global router's set-up when asked for.

**R4, exact window solve: not built.** The design called for a multi-commodity-flow model in CP-SAT, which is not
available here (no OR-tools C++ library). Its cheaper stand-in, the group re-route of §17 (up to five connections,
every order), changed no board's result, and the cut and congestion measurements above say an exact window model
would mostly return "feasible, the heuristic just did not find it" on fan-outs it cannot represent at 2× pitch.

**R5, trial ordering: not built.** Ordering the last connections by how many others each traps is what the group
re-route explored exhaustively on small groups, without effect (§17).

## 21. Micro vias (M12, 2026-10-06)

`--micro-vias` (off): on boards whose rules allow micro vias and with more than two copper layers, a layer change
between an outer layer and the layer next to it may use a micro via of the net class's size (`uvia_diameter`,
`uvia_drill`, not below the board minimums) where a through via is blocked. The search tries it before a
blind/buried via; the commit keeps a through via wherever one is legal, so micro vias appear only where they are
needed; the exact check uses the micro via's own size over its two layers. No fixture allows micro vias on more than
two layers; on two four-layer boards with the setting switched on (EUC-VESC BJT, stm32f407riser; 20 M expansions)
routing was complete or unchanged, KiCad reported no error on routed copper, and no micro via was needed. Like
blind vias (§11): correct, no measurable gain on the boards at hand.

## 22. Successive halving for the portfolio (M10, 2026-10-06)

`--halving` (off): with more variants than threads, every variant runs on a small budget, the better half runs
again on twice as much, until as many are left as there are threads (Jamieson and Talwalkar, AISTATS 2016). Each
rung gets an equal share of the thread-time that `threads` variants would have used, so total work is the same. A
router run cannot be resumed, so every rung starts its variants from scratch; the best result of any rung is
returned, and the selection is deterministic with a work budget.

24 hard and nearly clean boards, 30 M expansions per thread, connections routed:

| Threads | The first variants, whole budget | All eight, successive halving |
|---|---|---|
| 2 | 12,402 | 12,385 |
| 4 | 12,508 | 12,451 |

Halving loses a little: its finalists run on a third (two threads) or half (four) of the budget, and choosing among
eight variants does not make up for that. With eight or more threads there is nothing to allocate. It would need
resumable runs to pay; kept off (D59). The knowledge base's variant choice (doc 06 T3) remains the way fewer
threads pick their variants.

Halving does not combine with the options that continue from earlier routes, since every rung starts from nothing: rounds
(`--relax`, `--rounds`, `--round-work`, `--ramp-from`, `--island-slack`) and a warm start (`--state-in`, the relax rescue's
warm pass, §71). With any of them all the variants run the rounds and halving is off, and stderr says so (D166). Before,
halving returned before the rounds were set up, so `--relax` was ignored without a word (issue #63). So was the rescue, which ran
as a second plain halving run. The portfolio's own four rounds on breakout boards are a default, not an option asked for, and
halving still replaces them.

## 23. Escape planning: what is left of M9 (2026-10-06)

Two items of §12 and §14 stay unbuilt, and M9's gate is not met.

- **Negotiated-congestion fallback for escapes.** The flow planner it would fall back from (§14) routes fewer
  connections than the simple corridors of §12 (7 deep-array boards at a fixed budget: no plan 2,687, corridors
  2,736, flow 2,703), so it is off, and the corridors are reservations that the router's ordinary negotiation
  already overrides at twice the crossing cost. There is nothing for a second negotiation to arbitrate.
- **Escape templates in the knowledge base.** A template would store a package's corridor plan for reuse. Planning
  takes 0.1–2 s per board (§12) and its benefit is a few connections on some boards, so a cache of it would save
  no measurable time and add no routed connection.

**Gate** ("the BGA boards of the academic set complete"): not met. On the 17 PCBench boards with BGAs and dense
packages, 41 % are clean, 47 % of the 15 on which every pin can escape under the rules the judge applies (§12);
Freerouting 2.5 completes 24 %. The limit is the same one §16–§20 measure: fan-outs under KiCad's default rules, on
boards whose own routed versions do not pass those rules.

## 24. Differential pairs: twists, per-pair skew, and what the failures are (M12, 2026-10-06)

**Why pairs stay uncoupled** (`TM_DEBUG_PAIRS` now tags each attempt; 18 boards, 59 pairs, first attempts): 63 of
120 attempts couple. Of the failures, 26 are tagged "pin order mirrored between the ends" and 8 "an end pad already
carries routed copper"; but 20 of the 26 are one pair (OtterPillG's USB pair, from a bottom-side connector with no
via site) tried again and again, and pairs that join routed copper mostly succeed (13 couple, 8 do not). 24 of the
59 pairs have a half with more than two pads. So neither situation is the large class the earlier note assumed.

**Twists** (on with pair routing; `--no-pair-twists`). A new move of the coupled search (`kTwist`): the right half
changes layer first, the halves cross while they are on different layers, the left half changes layer last, and
the search continues on the new layer with the sides swapped. In the pair's frame, with D = offset + via offset:
right half (0, −off) → via (hj, −vo) → (hj + D/2, −vo) → (hj + 3D/2, +off); left half (0, +off) → (hj + D/2, +off) →
(hj + 3D/2, −vo) → via (hj + 2D, −vo) → (2hj + 2D, −off). Each track keeps at least D from the other half's via,
which is the distance the coupled via pair keeps; both halves get one via and the same length. Every segment and
via is checked exactly, and the finished pair is verified like any other. It costs a via pair plus its uncoupled
length, so the search uses it only where the pin order asks for it.

18 boards, 59 pairs, 30 M expansions: one pair gains coupling (USB-C-Screen-Adapter L3: 0 → 86 %), none loses;
pairs at ≥ 80 % 18 → 19, at ≥ 50 % 35 → 36, median share 57 → 63 %; connections routed 2,210 → 2,212. The
`diff_pair` test is unchanged (five pairs 91–94 % coupled, KiCad-clean).

**Per-pair skew limits.** `RouterOptions::pair_net_skew` gives each pair of `pair_nets` its own limit; pairs found by
the component rules take USB2-02's `max_intra_skew_mm` (1.27 mm). A custom skew rule of the board wins, then the
pair's own limit, then `--pair-skew-mm`.

**Still not built:** a pair ending on routed copper as such (the pair's ends are pads; the count above says it
rarely matters), pair-aware global routing, arcs, skew in picoseconds, both halves meandering together.

## 25. Finer lattice instead of a gridless arm; learned models (M12, 2026-10-06)

**The question behind a gridless router** is whether geometry finer than the lattice finds routes the lattice
misses. Twelve nearly clean boards, all eight variants, default pitch at 30 M expansions against half the pitch at
120 M (the same coverage per unit of work):

| | Default pitch | Half pitch |
|---|---|---|
| Connections routed (12 boards) | 4,140 | 4,153 |
| Boards complete | 0 | 1 (robomezzi 282 of 282) |
| Better / worse boards | | 9 better (teensy-fx +9, V2X +5, MicroMaple +4), 2 worse (dorkyboard −8, mechkeys_58r −4) |

So finer geometry helps some fan-outs and costs four times the work. It is taken as a portfolio arm: the
cheap-vias variant routes at half pitch when the lattice has fewer than a million points per layer (it already
routes large boards at twice the pitch). Side by side on the KiCad-judged tiers (8 variants, 120 s, with and
without the arm): tier B 27 → 28 clean of 40 (USBI2C01 and SALSAFLOCK gained, serial_gw lost) and 5,156 → 5,163
routed; tier C 18 → 18 clean of 30 and 9,506 → 9,514 routed; no board gained errors. On (D63; `--no-fine-variant`).

**A gridless tile-plane arm is not built.** The half-pitch result bounds what it could add on these boards (about
0.3 % more connections), and the failures that remain are fan-outs that do not fit under the default rules at any
resolution (§17, §20). It would be a second router; the finer variant takes most of the gain for a line of code.

**Learned ordering and congestion models are not built.** What they would learn is measured to matter little here:
every order of small conflict groups changed no board (§17), jittered and reversed orders are already portfolio
arms whose wins are spread evenly (each of the eight variants wins between 9 and 46 of 172 boards), tile congestion
is absent (§16, §20), and the knowledge base's bandit already chooses variants per board from past runs (doc 06).

## 26. Plane-aware routing of all-SMD boards (2026-10-07)

**The case.** Small boards put every part on the outer layers and give whole inner layers to ground and supply
planes: no pad touches a plane, every plane pin needs a via, and the planes cover the board. On one such board (a
private 6-layer wearable: two GND planes and a supply plane inside, a 0.4 mm-pitch WLP, a 0.5 mm-pitch QFN, a BLE
module, a 32 kHz crystal; 167 connections) the router stopped at 94/167 with no via at all:

1. Zone fills are fixed copper of their net, so a via of another net through a full-board plane was illegal
   everywhere, and a GND via crossed the supply plane. Rule areas "no tracks, vias allowed" on the plane layers,
   which keep the planes whole, blocked vias too (D65).
2. `plan` drops zone-only clusters, so a plane that no pad touches was never a target and GND pads were wired to
   each other on the signal layers.
3. With planes as targets, the cheapest plane connection is a via at the pad centre: about 100 vias landed in pads
   (0.5 mm vias in 0.25 mm QFN pins and 0402 pads).
4. An inner WLP ball (0.25 mm lands, 0.15 mm gaps) looks free locally (the diagonal gap fits a track), but every exit
   ends on another ball, and there is no dog-bone site at 0.4 mm pitch.
5. The 32 kHz crystal line, routed in shortest-first order and ripped by negotiation, ended 25.7 mm long with four
   vias.

**What was built** (all opt-in except the keep-out fix):

| Part | What |
|---|---|
| Keep-outs (D65) | A rule area blocks tracks if it forbids tracks and vias if it forbids vias. Before, only areas forbidding tracks were read, and they blocked vias too |
| `--soft-zones` (D66) | `Obstacles` skips zone fills in `copper_state` and `fixed_code`; KiCad refills around the new copper. `plan` keeps zone-only clusters of a net that has pads, when their fill is at least 1 mm² (a sliver of a stale fill is no target) and a pad of the net can reach it, and never plans a connection between two zone-only clusters. Teardrops are never targets, and a via joins every same-net plane it passes through (§32) |
| `--keep-vias-off-pads`, `--vias-off-pads-below MM` (2; D67) | A via probe treats single-layer pads narrower than the limit, of any net, as obstacles at net-class clearance, also in the cached `fixed_code` (net-independent, as the cache needs). Exposed pads still take vias |
| `--via-in-pad` (D68) | `pad_cells` offers the pad centre on every other layer, with the board's minimum via (`min_via_diameter`, `min_through_hole_diameter`; no via when they could not be read, with a warning), for inner balls (a round pad with a pad of its footprint one ball pitch away in each direction of the footprint's frame, found once per board) and for pads with no legal own-layer cell. The penalty is four vias at the current via price, charged on either end (`src.cost`, and on entry to a target cell). One via per pad: a pad whose via another connection placed is not offered again. `commit` adds the via, checked with the pad exemption |
| `--first-nets A,B` (D69) | Connections of the named nets go first in `plan`'s order (after learned priorities) and again after every restart; `commit` and the via clean-up (`lns_vias`) do not rip them for other nets |

**Measured.** Synthetic board `tests/boards/plane_smd` (4 layers, every part SMD, filled GND / +3V3 planes inside,
3 M expansions, 2 variants; KiCad 10 DRC after `--refill-zones`):

| Options | Routed | Vias | GND / +3V3 track | KiCad errors / unconnected |
|---|--:|--:|---|---|
| defaults | 41/47 | 0 | 39.7 / 86.6 mm | 0 / 6 |
| `--soft-zones` | 48/49 | 38 | 6.0 / 1.6 mm (vias in pads) | 0 / 1 |
| + `--via-in-pad` | 47/49 | 40 | 6.0 / 1.6 mm | 0 / 2 |
| + `--keep-vias-off-pads` | 49/49 | 42 | 15.9 / 10.7 mm | 0 / 0 |
| + `--first-nets XIN,XOUT` | 49/49 | 42 | 15.9 / 10.7 mm | 0 / 0 |

`--via-in-pad` belongs with `--keep-vias-off-pads`: alone, plane vias crowd the edge of the ball array and box in two
edge balls. `--first-nets` changes nothing here (the crystal is not contested); on the private board it took the
crystal lines from 25.7 mm with four vias to 4.3 and 5.1 mm with one via each. Default behaviour and the quick tier:
see the pull request that brought this section (numbers measured on the merged tree).

**Not built.** The options are in no portfolio variant and are not chosen automatically (a board with inner planes and
only SMD pads could switch `--soft-zones` and `--keep-vias-off-pads` on by itself; the component-rule catalogue could
feed crystal nets to `--first-nets`). The output keeps the old, now stale fills: refill before judging. Connectivity
still trusts the stale fills during routing (a fill that a refill would split is one target); since §36 the route
job refills in memory afterwards and routes what the refill left unconnected. `--first-nets` takes net names only,
and the protected nets may rip each other. A second connection at a pad that already has a via in it must use the
pad's own layer.

## 27. Custom-rule routing (2026-10-06, D72)

**Before.** Any custom rule disabled the obstacle cache and cost-to-go fields.

**What was built**

| Rule | Router | DRC (`tracemaker drc`) |
|---|---|---|
| `disallow track` by net, net class, type or layer, including `inDiffPair` | `RuleEngine::track_allowed` supplies per-net layer masks for pad cells, escapes, planar moves, via landings, diff-pair legs, escape corridors and fields. Through vias may pass through disallowed track layers. | `items_not_allowed`, once per item |
| `disallow via`, `through_via`, `micro_via`, `buried_via` or `blind_via` with those conditions | `via_allowed(net, type)` is a per-net switch for each via type. `via` or `through_via` matching a through via on any layer leaves the net without vias of any type (blind, buried and micro vias are only tried where a through via is blocked). Blind/buried router probes have no span yet, so either keyword conservatively stops both; `micro_via` alone stops micro vias. | `items_not_allowed`; `blind_via` has exactly one outer span endpoint, `buried_via` none, micro remains separate (D80). |
| Positional, footprint or pad-dependent `disallow` (`insideArea`, `intersectsArea`, `enclosedByArea`, courtyard functions, `memberOfFootprint`, `Reference`, `Pad_Type`, `Pad_Number`, `Pin_Name`, `Width`, `Size_X/Y`, `Position_X/Y`) | Applied to every new track and via with its actual shape, width, position and span, in the exact checks before commit, escapes, pair legs and clean-up, and in the search's lattice tests (§34, D82). Not warned. | Nanometre-valued properties and comparisons; intersection/enclosure of copper, common area layers and physical front/back courtyard polygons (§33, D80). |
| Rules whose condition does not parse, uses an unknown property/function anywhere, or contains a single numeric literal without units | Not applied; warned by name. | Not reported, including an unknown symbol in a short-circuited branch. `Parent.Reference` is not an alias (D80). |
| Rules that use a KiCad function TraceMaker does not evaluate (`hasNetclass`, `hasComponentClass`, `fromTo`, `isMicroVia`, `isBlindBuriedVia`, `isBlindVia`, `isBuriedVia`, `isCoupledDiffPair`, `getField`, `memberOf`, `memberOfGroup`, `memberOfSheet`, `memberOfSheetOrChildren`, `insideCourtyard`, `insideFrontCourtyard`, `insideBackCourtyard`) | Kept, because KiCad applies them; warned by name. The call is taken as false, so the rule holds where the rest of its condition decides: `A.NetName == 'X' \|\| A.hasNetclass('Y')` still applies to X. | The same; a `disallow` whose evaluation reached the call is not reported (D80). |
| Matching `disallow` with `(severity ignore)` | Later matching rules for the same item type win, including ignore exceptions. | Ignore clears that item type's selected violation; different disallow types accumulate (D80). |
| Item `A.Layer` versus `(layer ...)` / `existsOnLayer` | Static track/via gates retain the same distinction. | Own track layer; pads use footprint side, including PTH; vias have no layer property. A zone uses its source layer, not a fill projection; a multilayer zone has an unset layer ID (`==` false, `!=` true). Layer selectors and membership still examine occupied copper layers (D80). |
| `disallow hole / footprint / text` | Not applied; warned by name. | Left to KiCad |
| `physical_hole_clearance` | Between a hole and any other item's copper, whatever the nets, as KiCad reports it. `Obstacles::physical_copper_state` tests new tracks and via pads against the holes of pads and vias; `physical_hole_state` tests a new via's hole against copper; both against fixed and routed items, in the exact check before commit and in the search's cached and routed checks. A net whose vias the rule sets against its own tracks (an unconditional rule does) gets no vias: the tracks that end in a via touch its hole. For the same reason a track cannot end on a plated pad of its own net under such a rule. | `hole_clearance`, once per hole and item, any net |
| `physical_clearance` (D167, issue #64) | Between any two copper items, whatever the nets: KiCad's provider has no net test, so a via in a pad of its own net breaks `A.Type == 'Via' && B.Type == 'Pad'`. `Obstacles::physical_state` tests new tracks and vias against fixed and routed copper in the exact check before commit and the routed checks; `physical_codes` gives the per-class caches a pad's net (a track of that net may touch it) or a block. A pair with a track of one net is left out, because a track meets its net's copper wherever it connects; a rule that matches such a pair is named in a warning, and KiCad reports each contact. A net whose vias the rule sets against its own tracks gets no vias, as above. Zone fills do not keep it (the refill warns). | `clearance` with the rule's name, once per pair (an item against a zone fill once per zone and layer), any net, severity from the rule; a later matching rule with `(severity ignore)` turns it off |
| Custom `hole_to_hole` (D168, issue #52) | `RuleEngine::router_hole_to_hole`: the board minimum raised to every applied rule's minimum, kept between a new via's hole and every other hole (exact check, cached via codes, routed vias, pair via offsets, legaliser). A rule with a condition or a layer is kept everywhere, as D140 keeps `hole_clearance`, and warned by name: `A.Net != B.Net` at 0.5 mm also spaces a net's own vias 0.5 mm apart. | Exact, per pair of holes, with `Net` evaluated |
| Custom `edge_clearance` (D168, issue #52) | `RuleEngine::router_edge_clearance`: the board minimum raised to every applied rule that can hold for a new track or via (each net's track and via asked on each layer; a positional condition is assumed to hold), kept for all new copper and against non-plated holes. A rule for zones or pads only leaves it alone; one that misses some tracks or vias, or has a layer, is warned by name. | Exact, per item |
| Keepout rule areas | Tracks and vias use their respective keepout flags (§26, D65). | Unchanged |

Disallow masks retain the per-class cache. Physical-hole and physical clearance rules do too when independent of `NetName`, `Net`, `NetClass`
and `inDiffPair`, and clearance rules when independent of `NetName`, `Net` and `inDiffPair` (cached via codes probe a via, so
`Type`, `Width` and position conditions agree with the exact check). Other constraints are not read per point, and
rules that cannot be read are not applied, so neither needs exact checks (D139).

KiCad's violation names and counts were checked with kicad-cli 10.0.3. Example: inner layers for GND only;
no via in an SMD pad except on U1.

```
(rule "Inner layers carry GND only" (layer inner) (condition "A.NetName != 'GND'") (constraint disallow track))
(rule "No via in SMD pad (except U1)" (constraint physical_hole_clearance (min 0.05mm))
  (condition "A.Type == 'Via' && B.Type == 'Pad' && B.Pad_Type == 'SMD' && B.Reference != 'U1'"))
```

**Results.** On a private 4-layer sensor board (218 connections), the example rules give parity on all 120
`items_not_allowed` violations and 63 of KiCad's 64 `hole_clearance` pairs. The missing pair is a paste-only pad
on U2, absent from the copper model; the same via is reported against its copper pad. Three existing J2/J5 hole
clearances from two fixed footprints are reported by TraceMaker but not KiCad.

At the same placement, 20M work and 8 variants: without rules, 218/218 routed, 119 non-GND inner-layer tracks,
64 vias in SMD pads and one via in J5's keepout. With rules, 208/218 routed, no inner-layer track, no via in a
non-U1 SMD pad, nothing in J5's keepout and no added KiCad DRC error.

## 28. Search speed on fine lattices (2026-10-06, D73)

**Before.** On the private board, project rules give a 0.05 mm lattice. The placement loop's 20M-work route
check (8 variants) took ~140 s, including ~1–2 s for Metal fields. CPU profiling (`sample`) identified these costs.

**What was built**

| Part | Cost before | Change |
|---|---|---|
| `DesignRules::class_for`, `Router::Impl::cache_for` | ~80% in wildcard/regex lookup | Resolve classes once per net; retain the last cache lookup. |
| `Probe` (`obstacles.cpp`) | ~20% after class caching | Reuse rule-probe items in a per-thread pool. |
| Via checks, `Obstacles::routed_via_state` | ~35% of search | Skip checks when the bare via cost cannot improve another layer; check layer-independent routed holes once. |
| PathFinder history | ~9% of search | Cache history with cell state; history changes only between searches. |

**Results.** The 20M check fell from ~140 s to ~10 s; the 5M check from ~32 s to ~4 s. Outputs at both budgets
are byte-identical. Fewer filled via-cache entries leave more cells unknown to the field, increasing total
expansions by 0.01% without changing output there (see "Checked at the merge" below: identity is measured, not
guaranteed).

**Second round** (2026-10-06). On the same 20M check, `/usr/bin/time -l` instructions retired repeated within
0.2%; wall and user time varied ±20% with shared machine load. Runs used `--threads 2`; work-budget output is
thread-count independent. Peak memory is ~0.4–0.8 GB per concurrent variant (2.8 GB at 2 threads, 6.3 GB at 8).

| Part | Change | Effect |
|---|---|---|
| `Obstacles::fixed_via_code` | One copper query across layers; check holes, edges, keepouts and mask openings once. Grid tests compare with `fixed_via_code_reference`. | user CPU −7% |
| `Shape::set_point`, `closer_than_disk` | Reuse scratch disks and test routed via holes without shape allocation. | user CPU −10% |
| `seg_seg_closer` | Reduce a degenerate segment to one point-to-segment test; exact parity with the general four-way test. | instructions −3.5% |

Outputs remain byte-identical at 5M and 20M on the private board; quick tier 30/30.

**Public boards** (`bench/speed_ab.py`, Apple M4 Pro): the engine before and after D72–D73 on the same boards,
one variant, one thread, CPU fields, fixed work. Instructions retired from `/usr/bin/time -l`.

| Set | Work | CPU s before → after | Instructions | Speed-up | Output |
|---|--:|--:|--:|--:|---|
| 10 large PCBench boards (`bench/m6_bench.py` set; no project files, default rules) | 30M | 100.7 → 83.2 | 1,511 G → 1,221 G | 1.21× (1.09–1.32×) | 10/10 identical |
| 6 small KiCad demo projects (`--demos`; net classes with name patterns) | 2M | 184.1 → 75.8 | 5,023 G → 2,019 G | 2.43× (2.15–2.73×) | 6/6 identical |

The gain is largest where net classes use name patterns, which the old per-cell lookup matched every time.
The two largest demos (vme-wren, jetson-agx-thor) route nothing within 1M work and take 128 s and 60 s doing so
(jetson 2.1× faster after, vme-wren unchanged); where that time goes is not yet profiled.

**Checked at the merge** (2026-10-07, Linux, GCC 15, x86-64; the merged tree against the router before it, both
with CPU fields, `--seed 7`, no knowledge base):

| Set | Budget | CPU s before → after | Speed-up | Output |
|---|--:|--:|--:|---|
| 8 PCBench boards (1Bitsy, Aleste-520EX, chirp, CoreOne, MonApollo, decelerator4030, logicbone, sbc) | 3M, 8 variants, 1 thread | 49.9–78.9 → 38.4–63.5 | 1.13–1.49× | 8/8 identical |
| KiCad demos complex_hierarchy, pic_programmer (project rules, net classes with name patterns) | 3M, 8 variants, 1 thread | 1,079 → 475; 1,364 → 613 | 2.27×, 2.22× | 2/2 identical |
| KiCad demos RoyalBlue54L-Feather, CM5_MINIMA_3 | 1M, 2 variants | 173 → 74; 773 → 338 | 2.33×, 2.29× | 2/2 identical |
| 36 further multilayer PCBench boards | 600k, 3 variants | not timed | | 36/36 identical |

The machine was shared, so the times are indicative. Output is also the same at 1 and 3 threads (2 boards).

*Identical output is measured, not guaranteed.* The via-check skip leaves fewer via codes in the per-class cache,
the cost-to-go field then knows fewer blocked via cells, and the searches expand a different number of states:
on 1Bitsy five of the seven variant lines compared differ (for example 941,956 → 945,052 expansions) while the
routed board is byte-identical. The work budget counts expansions, so where a budget ends mid-search the two
routers can stop at different points. All 48 boards above gave identical files; a board that does not is
possible, and the skip has no switch to turn it off for a comparison.

*Reference paths (CLAUDE.md rule 3).* Tested against a reference: the one-pass `fixed_via_code` against
`fixed_via_code_reference` on a grid of points (with custom rules, and with soft zones and vias off pads, §26),
and the degenerate-segment path of `seg_seg_closer` against the four-way test on 60,000 random cases. Checked by
reading only, with no test of their own: `closer_than_disk` against `closer_than` with a point shape,
`routed_via_state` against the per-layer `routed_state` loop it replaced, the history cost cached with the cell
state, the per-net class table, the last-lookup memo in `cache_for`, and the via-check skip itself. The
byte-identical boards exercise all of these together.

**Reverted.** A 4-ary open heap and pre-rule bounding-box filters gave no measurable gain. Combining routed
queries was slower; per-layer/via-only routed indexes gave −2% within noise and added five indexes; a combined
physical-hole query gave −0.3%.

**Remaining costs.** Open list ~16%, routed-copper queries ~17%, fixed-copper via checks ~16% (half rule
evaluation), fields ~10%. Fixed-obstacle caches remain per variant: up to eight copies of the same lattice
codes; sharing them needs a thread-safe cache.

## 29. Layer limits: layers without tracks, and dearer layers (issue #6, 2026-10-07)

**The problem.** On a signal / power / ground / signal stack the router treated all four layers alike and put
about a third of its track length on the two plane layers. There was no way to say "keep the planes whole" or
"use them only when nothing else works".

**Two options, both off by default** (layer names as KiCad writes them, the file's own names, or the user's
layer names; an unknown layer or a bad factor stops the run with an error instead of being dropped):

- `--no-tracks-on In1.Cu,In2.Cu`: these layers get no new tracks. Vias still pass through them, and a via may
  still end a connection in the net's own zone fill there, which is how a pad reaches its plane. A pad that
  exists only on such a layer has no legal exit and stays unrouted (the CLI counts them in a warning).
- `--layer-cost In1.Cu=4,In2.Cu=4`: a track on that layer costs that many times its length (1 to 1000). The
  layer stays available; the search takes it only where the detour on the plain layers would cost more.

**How.** A layer without tracks is taken out of every net's allowed-layer mask, the same mask that custom
`disallow track` rules fill (§27), so the A*, the reachability pre-check (§13), the cost-to-go field, pad
endpoints and escapes, the coupled-pair search and the escape planners all see one thing. Two additions serve
both: a via may land on a layer the net has no tracks on where that cell ends the connection in the net's own
zone fill, and `commit()` rejects any segment on such a layer before the exact check, whatever produced the
path. The cost factor multiplies the planar step cost per layer in integer per-mille arithmetic (rule 2).
Factors below 1 are refused: the octile and field heuristics are lower bounds only if no track costs less than
its length. With both options unset, no cost or test changes, and the output is byte-identical (10 PCBench
boards at 5 M work units; the quick tier is unchanged).

**Measured** on six four-layer PCBench boards (4 variants, 60 s per board, KiCad as the judge):

| | Routed (of 1,078) | Boards complete | Track on In1/In2 | Added DRC errors |
|---|--:|--:|--:|--:|
| Defaults | 1,058 | 5 | 2,193 mm of 6,512 (34 %) | 0 |
| `--no-tracks-on In1.Cu,In2.Cu` | 1,038 | 3 | 0 mm of 6,467 | 0 |
| `--layer-cost In1.Cu=4,In2.Cu=4` | 1,054 | 4 | 430 mm of 6,734 (6 %) | 0 |

**Limits.**
- The limits apply to every net. A per-net limit is a KiCad custom `disallow track` rule (§27).
- A dear layer that cannot be avoided makes that search wider: the heuristics measure plain length, so the
  search first exhausts everything cheaper (a 15-fold expansion count on the test board where every way across
  costs four times). A field computed with per-layer step costs would remove this; it needs the same change in
  the CPU reference and the CUDA kernel and is not built.
- The global router and the cut report (§16, §20) still count capacity on every layer, so `--cut-report` may
  call a board routable that is not once layers are closed. Its proofs of "unroutable" stay valid.
- Planes that no pad touches are still not connection targets; only a net whose fill already holds one of
  its pads gets vias into it.
- The Python bindings and the KiCad plugin do not expose the two options yet.

## 30. Coupled-pair search: rejected candidates are work (2026-10-08)

**Before.** A pair attempt (§15) counted only the states it closed. Building and checking the legs of start and goal
candidates was free, and the attempt never looked at the work budget or the time limit until it ended. On a board
whose fills hug its pads every leg fails, so an attempt checks tens of thousands of candidates at about zero work:
stripped CM5 with its fills kept and `--diff-pairs` ran 1,048 s at `--time 900` with 130,247 work units counted, and
at `--work 20000` it ran 635 s. A sample put 98 % of the time in the start legs' exact checks against fill polygons
(17,742 vertices for the largest).

**What was built** (D77). Every exact segment check of a leg, legal or not, is a work unit, as is every closed
state. The attempt adds its work to the router's total every 64 steps (a step is one candidate or one state) and
then checks the budget and the time limit, so a budgeted run stops inside an attempt, deterministically, and a
long attempt stops at the time limit instead of finishing first. Nothing is committed before the attempt's goal
check, so stopping leaves no partial pair. The attempt's state budget is unchanged and leg checks get no cap of
their own: a version that capped them at the state budget lost coupling on three of 18 boards at 30 M, where a
pair needs many rejected candidates before its first legal one. `RouteResult::pair_work` and the route summary's
`pair_work` report the part of the work spent in pair searches.

**Results.**

| Check | Before | After |
|---|---|---|
| CM5 (fills kept), `--diff-pairs --time 4` | 15.8 s | 4.1 s |
| CM5 (fills kept), `--diff-pairs --work 20000` | 635 s, 34,754 counted | 3.4 s, 20,051 counted, same output at 1 and 2 threads |
| Quick tier (no pairs), 1 M work | – | byte-identical on all 30 boards |
| `diff_pair` test (USB hub, 15 M) | 113 / 113 | byte-identical, 429,115 of the work in pairs |
| 18 pair boards of §15, `--diff-pairs`, 30 M | – | 17 byte-identical; PmodHDMIIn routes 112 / 116 as before with less coupling (54 8 41 56 → 44 8 4 48 %), because 958,420 of its 30 M now go to leg checks; at 30,958,420 the output is byte-identical to the old 30 M |

Results at a fixed `--work` with pairs on therefore shift a little: the same budget buys less routing where pair
searches check many candidates. The time limit now ends a pathological attempt, but a work budget alone still does
not bound its wall time: one leg check against a fill of 17,742 vertices costs about 0.3 ms, because
`Obstacles` tests a shape against a whole fill polygon. Answering it from nearby edges with `geom::PolygonIndex`,
as the DRC does (§19), is the speed fix and is not built here.
## 31. Router obstacle tests against zone fills through the edge index (2026-10-08)

**Before.** The DRC answers shapes against zone fills from nearby edges (§19, D55), but the router's `Obstacles`
still tested every probe against every edge of every fill it came near: the fixed-copper codes of the lattice,
the exact segment and via checks, and physical hole rules. On boards whose fills have thousands of vertices this
was most of the run: stripped CM5 with its fills kept spent 21 s on 2 M work units, and one coupled-pair leg check
against its largest fill (17,742 vertices) cost about 0.3 ms.

**What was built** (D78). `Obstacles` builds a `geom::PolygonIndex` for each zone fill at construction (the DRC's
`drc::ZoneFills`) and asks it in place of the per-edge loop wherever a probe meets a fill (`item_closer`). The
index's answer equals `closer_than` against the fill (the `[geom]` equivalence test); the linear loop stays as the
reference path (`Obstacles::set_linear_zone_tests`), and a test compares the two over segment, disk, via,
fixed-code and fixed-via-code queries around a fill with 160 teeth and a notch, with a physical hole rule.

**Results.** Same work budget, one variant, CPU fields; every output byte-identical to the old binary.

| Boards | Before | After |
|---|--:|--:|
| `speed_ab.py --demos`, 10 M (six KiCad demos with fills and project rules) | 514.9 s, 7,329 G instructions | 118.7 s, 1,066 G (tinytapeout 200 → 7 s, kit-dev-coldfire 56 → 5 s, CM5_MINIMA_3 175 → 93 s) |
| vme-wren / jetson-agx-thor, routing stripped, 1 M | 29.5 / 49.3 s | 5.8 / 3.8 s |
| CM5 (fills kept), 2 M, two threads | 21.0 s | 1.6 s |
| CM5 (fills kept), `--diff-pairs`, 2 M, with §30 | 351 s | 2.3 s |
| `speed_ab.py` PCBench, 10 M (10 boards) | 52.6 s | 52.4 s |
| Quick tier, 1 M (30 boards) | – | byte-identical |

Peak memory is unchanged (tinytapeout at 10 M: 2.82 GB peak footprint both); the index adds about 3 MB there.
`speed_ab.py` reports resident size, which macOS lowers by compressing pages in long runs, so its "before" column
reads lower on the slow boards.

**Limits.** Fills are indexed as read; the router never changes them, so the index stays valid (`--soft-zones` skips
fills before they are tested). The plane-target test of a soft-zone connection (inside the fill and no edge within the
track's half-width) still walks all edges, once per lattice cell it asks about; its answers are cached per cell.
## 32. Plane targets: teardrops, unreachable planes, and planes a via passes through (2026-10-08)

**Before.** Three ways the plan of §26 asked for connections that could not or need not be made:

1. A teardrop (a zone with `(attr (teardrop ...))`) was a zone like any other. When routing is deleted, the
   teardrops stay; an orphaned one of a signal net became a plane target with `--soft-zones` (RoyalBlue54L: zone
   targets on SWDCLK, RESET and SDA), and in every mode a teardrop attached to a pad was a target for the net's
   other pads.
2. A plane that no pad of the net could reach (no vias for the net, from `disallow via` or without vias at all)
   still replaced the pad-to-pad connection: each pad got a connection into the plane, and none could be routed.
3. A through via from a pad into one plane passes through the net's other planes, but the plan's connection to
   the second plane was routed anyway, with another via.

**What was built** (D79).

- The reader keeps the teardrop attribute (`model::Zone::teardrop`); `plan` never makes a teardrop a target.
  Teardrops stay copper of their net for connectivity and, with `--soft-zones`, are as soft as other fills.
- `reaches(pad, zone)`: a connection from the pad can end in the fill by a via of a type the net may place (a via
  may end in the net's fill on any layer, §29), or by a track on a layer the pad and fill share and the net may use.
  A zone-only cluster is a target only if some pad of the net reaches it, and a pad is offered a fill only if it
  reaches it.
- With `--soft-zones`, every routed track or via records the same-net plane fills it touches (`drc::zones_touching`,
  1 nm, as the initial connectivity), and `joined` counts those as joined, so a later connection to a plane
  already reached is satisfied. The record follows the item; a rip removes it with the connection.

**Results.** Eight boards, routing stripped, 3 M work units, one variant, two threads; KiCad 10.0.3 after
`--refill-zones`:

| Board | Routed (`--soft-zones`) | Unconnected after refill | Defaults |
|---|---|---|---|
| complex_hierarchy (165 teardrops) | 65 → 84 / 84 | 34 → 3 | 77 → 84 / 84, unconnected 21 → 3 |
| RoyalBlue54L-Feather (263 teardrops) | 67 → 76 / 171 | 107 → 100 | byte-identical |
| multichannel_mixer, StickHub, sonde xilinx, pic_programmer, interf_u, plane_smd | equal | equal | byte-identical |

No board gained a DRC error. The quick tier is byte-identical (no teardrops; nothing changes without them unless
vias are forbidden). Tests (`[planes]`): a teardrop is read as one and is no target; an unreachable plane (no vias,
or a rule forbidding the net's vias) leaves one routed pad-to-pad connection where there were two failed plane
connections; with planes of one net on In1 and In2, two vias instead of three.

**Tried and dropped.** Keeping teardrops hard under `--soft-zones` (as track copper), on top of the target fix and
before the contact credit: RoyalBlue 108 → 100 unconnected at 3 M but 89 both at 10 M, complex_hierarchy equal; no
consistent effect, so they stay as soft as other fills.
## 33. Custom-rule conditions: KiCad 10 parity (2026-10-08)

**Before.** The 61-case custom-rule corpus matched 35 cases and disagreed on 26. Comparisons discarded unit
suffixes, unknown symbols could hide behind short-circuiting despite a "rule not applied" warning, and area
enclosure used bounding-box corners. Vias acquired the DRC pass's layer; ignore rules and blind/buried spans
were not distinguished.

**What was built** (D80).

| Semantics | Deciding KiCad 10.0.3 cases |
|---|---|
| `<`, `<=`, `>`, `>=` and numeric equality/inequality; dimensional properties are nanometres | `width_gt_mm`, `position_anchor_x_le_zero`, `size_x_mm`, `size_y_half_mm`, `size_x_mil` |
| Literal scaling without rounding, retaining fractional nanometres; equality is exact in double precision, so `A.Width == 1.001mm` (1000999.9999999999 nm) does not match a 1.001 mm track. A literal is a sign, digits and an optional fraction: no leading dot, no exponent | `width_eq_mil`, `literal_mm_mil`, `fractional_nm_constant`, `fractional_nm_not_zero`, `number_inexact_*`, `number_leading_dot`, `number_exponent` |
| Exact case-sensitive unit vocabulary: `mm`, `mil`, `in`, `deg`, `fs`, `ps`, including spaced suffixes; time scales to attoseconds | `width_gt_in`, `width_eq_spaced_mm`, `width_eq_deg`, `width_eq_250fs`, `width_eq_quarter_ps`, `literal_ps_fs` |
| One numeric literal without units drops the entire condition, even in an unused branch; multiple numeric literals permit bare internal-unit values | `width_ne_double_or`, `width_gt_double_or`, `width_eq_integer_multiliteral_false_or` |
| Quoted dimensions remain strings: equality with a number is false, inequality true, relational conversion is zero | `size_x_quoted`, `width_eq_quoted_mm_or`, `width_ne_quoted_mm`, `width_gt_quoted_mm` |
| `\|\|` binds tighter than `&&`, and `!` tighter than the comparisons, unlike C: `a && b \|\| c` is `a && (b \|\| c)`; `!A.NetName == 'X'` compares the negation with `'X'` and is never true | `precedence_and_or`, `precedence_or_and`, `precedence_mixed`, `precedence_not_eq`, `precedence_not_ne` (KiCad 10.0.6) |
| Properties and functions unknown to KiCad drop the rule anywhere in the condition (a function KiCad knows and TraceMaker does not evaluate keeps it, see §27); invalid `Parent.Reference` aliases are removed; bare `L` remains undefined for unary disallow | `unknown_short_circuit`, `unknown_function`, `reference_A_Parent_Reference`, `reference_Parent_Reference`, `bare_layer_front`, `kicad_function_*` |
| A terminal unterminated single-quoted string extends to the end | `malformed_quote`; unmatched parentheses still fail (`malformed_paren`) |
| Later matching disallow rules win for the same item type; ignore clears that violation, not another type's ban | `severity_ignore`, `later_ignore`, `earlier_ignore`, `later_different_disallow`, `later_different_disallow_ignore` |
| Own item layer, also in paired clearance: tracks use their layer, pads the footprint side even for PTH/NPTH; vias have no layer property (`==`/`!=` false); multilayer zones expose an unset ID (`==` false, `!=` true), not a fill's layer | `item_layer_front`, `item_layer_back`, `own_layer_pads_front`, `own_layer_pads_not_front`, `zone_pair_*` |
| `insideArea` aliases intersection; common copper layers required; enclosure checks all rounded copper against actual contours, including holes and concavity | `area_insideArea`, `area_enclosedByArea`, `area_concave_*`, `area_hole_*` |
| Front and back courtyards are the footprint's own sides (`GetCourtyard(fp->IsFlipped() ? B_Cu : F_Cu)`): a flipped footprint's front courtyard is its B.CrtYd outline; the item's copper side does not matter. Footprint selectors are reference wildcards, or library-id wildcards when they contain `:` (courtyard functions and `memberOfFootprint`); closed lines/arcs/rectangles/circles/polygons, no interior for an open outline | `court_intersectsBackCourtyard`, `court_flipped_*`, `court_lib_id`, `membership_lib_id`, `court_line_*`, `court_arc_*`, `court_unclosed_*`; direct geometry tests cover circles, polygons and wildcards |
| Absolute transformed pad/via anchors; tracks/arcs have undefined positions (`==`/`!=` both false, relational zero-coercion) | `position_x`, `position_anchor_shifted_pad`, `position_anchor_rotated_pad`, `position_anchor_x_ne_zero`, `position_anchor_x_lt_one` |
| `Net` is the net code, a number: `A.Net != B.Net` compares two items' nets; `A.Net == 2` alone is one unitless literal and drops the condition, `A.Net == 2 \|\| A.Net == 99` compares codes (issue #52, KiCad 10.0.6). TraceMaker numbers nets in file order; KiCad 10 files name nets without codes, so a literal code may select another net than in KiCad | `net_code`, `net_code_lone`, `net_code_zero`, `net_ne_hole_to_hole`, `net_eq_hole_to_hole` |
| `Pad_Number` and `Pin_Name` are pad strings (case-insensitive, wildcards), undefined on other items; NPTH pads have an empty number, so `!= '2'` selects them and `== '1'` does not (issue #65, KiCad 10.0.6) | `pad_number`, `pad_number_other`, `pad_number_ne`, `pin_name`, `pin_name_wildcard`, `pin_name_ne` |
| Blind via spans touch exactly one outer layer; buried spans none; micro vias remain separate | `subtype_blind_via`, `subtype_buried_via`, `subtype_micro_via` |

The rejection of `um`, `cm`, `mils`, `inch`, `thou` and uppercase suffixes, and non-conversion of quoted
dimensions, are measured KiCad behaviour, not advertised language extensions. The unusual lone-unitless-literal
rule is also in [KiCad's compiler](https://github.com/KiCad/kicad-source-mirror/blob/10.0.3/common/libeval_compiler/libeval_compiler.cpp);
the unit list is in its [PCB evaluator](https://github.com/KiCad/kicad-source-mirror/blob/10.0.3/pcbnew/pcbexpr_evaluator.cpp).
Courtyards are prepared once, and area/courtyard queries use the existing integer geometry without a new
dependency. The new item-dependent conditions remain positional: the router leaves them to DRC and warns by
rule name. Static gates only acquire dropped-rule and typed ignore semantics; blind/buried probes without
a span retain the conservative router gate.

**Results.** Original corpus: 35/61 → 61/61 MATCH (26 → 0 mismatches). The expanded corpus matches all 166
cases, including 70 scalar/geometry probes and 30 paired-clearance probes. Five were added after a routed
board (kitspace_threeboard, ICs on the bottom) showed that KiCad's front and back courtyards are the
footprint's own sides: flipped-footprint courtyards and library-id selectors. Comparison uses violation
item/pair multisets, retaining repeated reports against different copper-layer fills rather than just counts.
`rule_parity` passes in 1.62 s without KiCad; a full KiCad 10.0.3 rejudge reproduces the frozen oracle.

**Re-judged with KiCad 10.0.6 (2026-10-09).** A full rejudge with KiCad 10.0.6 reproduced all 166 cases, and
`expected.json` is now frozen from 10.0.6. Conditions probed beyond the corpus showed differences, each fixed
and frozen as new cases:

- Operator precedence. `A.NetName == 'X' || A.NetName == 'Y' && A.Layer == 'B.Cu'` selects only the X track
  on B.Cu in KiCad; read as in C it selected every X track. Without parentheses a rule could apply to items
  KiCad exempts, or miss items KiCad checks. Eight `precedence_*` cases.
- `Width` is a track and arc property. Pads and vias have none (`==` and `!=` false, relational comparisons
  see 0), where the engine gave pads 0 and vias their diameter: `A.Width < 0.3mm` missed every via, and
  `A.Width > 0.5mm` selected them. Five `width_non_track_*` cases.
- Numbers. KiCad compares for equality exactly; the engine allowed 1e-9 nm, so `A.Width == 1.001mm` matched a
  1.001 mm track and `!=` missed it (KiCad: the reverse, because 1.001 × 10⁶ is not a whole number in double
  precision). `.3mm` and `3e-1mm` are not numbers in KiCad and drop the rule; they were accepted. Eleven
  `number_*` cases.
- Courtyards. A footprint whose courtyard is drawn as two overlapping or touching outlines has their union as
  its courtyard in KiCad; the engine rejected crossing outlines, so the footprint had no courtyard and its
  rules never matched, without a message. Outlines that touch are now merged (outlines clear of each other
  keep even/odd filling), and a courtyard that still cannot be read (open, self-crossing, Bezier) is named in
  a warning by `tracemaker drc` and `tracemaker route` when a rule uses a courtyard function. Six
  `court_overlap_*`, `court_touch_*` and `court_disjoint_*` cases.
- Functions KiCad knows and TraceMaker does not evaluate. Dropping every rule with a symbol TraceMaker does not
  know also dropped rules KiCad applies: with `(A.NetName == 'X' && B.NetName == 'Y') || A.hasNetclass('a')`
  on a 0.8 mm clearance rule, KiCad and the engine before D80 report the X–Y pair, and the engine after D80
  reported nothing. Seventeen functions that KiCad 10.0.6 compiles (listed in §27) now keep their rule, with
  a warning; the call is taken as false as before D80. Symbols KiCad does not know still drop the rule
  (`hasExactComponentClass`, `isThroughVia`). KiCad's property names are an open set and cannot be told apart
  this way: a rule with a property TraceMaker does not evaluate is still dropped, with its warning. Twenty
  `kicad_function_*` cases.

Cost on a large board (jetson-agx-thor-baseboard, 1,125 footprints, its own rules plus a clearance rule with
`A.intersectsCourtyard('U*') || B.intersectsCourtyard('U*')`): the DRC took 61.7 s against 5.1 s without the
rule, because the rule is evaluated for every pair of items and each evaluation matched the selector against
every footprint and tested whole zone fills again. Each selector is now resolved once when the rules are
compiled (the scan over all footprints stays as the reference path, with a test that both agree), and a fill's
result is remembered as for the area functions: 6.0 s, same report.

The durable corpus is `tests/integration/rule_parity/`: `generate.py` creates boards and rules in the build
directory, `expected.json` freezes KiCad item/pair multisets (10.0.6 since the rejudge above), and `run.py` runs only TraceMaker DRC.
`ctest --test-dir build/macos-metal -R '^rule_parity$' --output-on-failure` needs neither KiCad nor routing.
To refresh the oracle deliberately, run:

```
python3 tests/integration/rule_parity/run.py build/macos-metal/src/app/tracemaker build/macos-metal/integration/rule_parity --rejudge --kicad-cli /opt/homebrew/bin/kicad-cli
```

Only rejudging may skip (77) when KiCad is absent; ordinary regression runs fail on missing binaries or
item/pair differences. Raw DRC reports and logs stay in the build directory.

The `[rules]` filter passes 95,985 assertions in 32 cases. Full ctest, excluding the two version-specific
`kicad_drc_parity` / `kicad_drc_broken_parity` tests, reports 0 failures out of 180 (177 passed; GPU Philox,
KiCad edit round-trip and catalogue sync skipped). C++ compilation has no warnings; Apple's pre-existing
duplicate-static-library linker warnings remain unchanged.

Real-board comparison against `origin/main`: Jetson clearance 3,604 → 2,040; every removed report is a
Via–Zone pair previously given 1 mm by `(hs_zone_clearance` through `A.Layer == B.Layer`. The new paired
corpus independently confirms that this rule does not match vias in KiCad. Multilayer zones also retain
their unset own-layer ID across fills, including inequality and wildcard comparisons. Vme-wren's complete
violation and unconnected-item arrays are unchanged (22,362 clearance, 21 shorting, 1 dangling track,
92 dangling vias); its six new `fromTo` warnings name length-only rules that DRC does not evaluate.
The 14-board DRC parity manifest stays 13/14 both before and after: the existing tiny-tapeout
`annular_width` mismatch is KiCad 16 / TraceMaker 0. That harness caps counts at 199; the custom-rule
corpus and the real-board item diffs do not.

Quick tier: the same 30 PCBench tier-A boards before and after, one portfolio thread, 60 s per board, six
parallel jobs: 30/30 clean and complete, zero added KiCad DRC errors, and every routed board byte-identical.
Runs are `bench/results/d80-before-quick` and `d80-final-quick` (not committed).

**Limits.** This is parity for the named corpus, not all of KiCad's expression language. Bezier courtyard
graphics, near-closed endpoint snapping and KiCad's small courtyard deflation tolerance are not covered;
a courtyard that cannot be read matches nothing and is warned about by footprint reference.
Courtyard arcs/circles use the existing 5 µm-sagitta polygonization; containment is exact against the represented
copper cores and contours. Circle/polygon/wildcard courtyard behaviour has direct engine tests but no dedicated
CLI corpus case. Positional router enforcement and zone refill are unchanged.

## 34. The router obeys positional disallow rules (2026-10-08, D82)

**Before.** `disallow track` / `via` rules whose conditions depend on where the item is or what it is
(`insideArea`, `intersectsArea`, `enclosedByArea`, courtyard functions, `Width`, `Position_X/Y`, footprint
properties) were DRC-only (§27, §33). The router warned and routed through them. With two common rules on
eight PCBench boards (below), every routed board had KiCad `items_not_allowed` errors: 16 to 102 per board,
476 in all.

**What was built.**

- `RuleEngine::probe_disallowed` judges a new track or via the way `disallowed` judges board items: every
  custom rule in file order, the last match deciding (so `ignore` exceptions hold). The probe is the actual
  copper: shape, width, position, net and layers, and for a via its span, so `blind_via` and `buried_via` are
  told apart there (the per-net via-type switch keeps its conservative gate). `positional_disallow()` is set
  when such a rule names tracks or vias; without one, nothing below runs and routing is unchanged.
- Disallow keywords are compiled to bits. Area and courtyard functions resolve their name patterns once
  (`Condition::bind`), and an area's outline box rejects far probes before the exact test: the router asks
  these functions for every lattice point it visits.
- `Obstacles::segment_state`, `disk_state`, `via_state` and `via_state_span` (now with the via type) return
  "blocked" for disallowed copper. They are the exact checks of commit, escapes, diff-pair moves and legs,
  clean-up shortcuts, in-pad vias and failed-commit learning, so nothing the rules forbid is committed. A
  disk is judged on its copper (half the track width), not the lattice margin. A blind-via probe from the
  top layer to the bottom one is judged as a through via, which is what commit writes for that span:
  otherwise `disallow through_via` in an area was passed by the blind attempt that follows a blocked
  through via.
- Search: `point_state` treats the rules like fixed copper. A point is blocked when they forbid the track's
  copper there, and legal only "tight" when they forbid the disk with the lattice margin, so steps between two
  free points stay legal. `via_cost_at` judges the via itself (vias sit exactly on lattice points). These tests
  run outside the per-class obstacle caches, since a rule may name nets that share a class. Escape planning's
  track and via tests and its dog-bone reservations apply them too.
- The warning "the router does not avoid it" is gone; unparseable rules and unknown symbols are still warned.

Checking the result against KiCad found a parity bug in §33. KiCad's front and back courtyards are the
footprint's own sides, so for a flipped footprint `intersectsFrontCourtyard` means its B.CrtYd outline.
Footprint selectors containing `:` also match library ids. Both were fixed with five new corpus cases (D80).

**Results.** Without positional rules the output does not change. Every routed board was byte-identical to
`origin/main`: `quick` 30/30, `mid` 11/11 and `planes` 8/8 (the commands of doc 10 §4).

With rules, KiCad 10.0.3 judges the output with the board's `.kicad_dru`. Eight PCBench boards (Hangul,
d20, LogicBoxen, custom_cpu ALU, mechkeys, threeboard, Inkjet, scimpy) were routed at 3M work with:

```
(rule "no vias under ICs" (constraint disallow via) (condition "A.intersectsCourtyard('U*')"))
(rule "bottom clear under front ICs" (layer B.Cu) (constraint disallow track)
  (condition "A.intersectsFrontCourtyard('U*')"))
```

| | `origin/main` (rules ignored) | This change |
|---|---|---|
| KiCad `items_not_allowed` from routed copper | 476 (8 boards) | 0 |
| Clean boards (no added error, complete) | 0 | 3 |
| Mean completion | 97.6 % | 88.8 % |
| Router seconds, sum | 11.3 | 11.5 |

Part of the drop is work: the rules make routes longer, and at 20M work Inkjet, LogicBoxen and custom_cpu
ALU route completely and clean. The rest comes from the rules themselves. d20 stops at 249/282 (276/282
without the rules) and threeboard at 80/119, and their failures are reported boxed in. On d20 these are pins
whose only exits are vias under their own IC (the QFN-48 U8 and the 1 × 1 mm UDFN-6 parts); on threeboard,
pads of bottom-side ICs inside the courtyard that the rule closes on B.Cu.

A net-dependent area rule was also tested on multichannel_mixer (`planes` settings: 3M work, `--soft-zones`,
refill before judging). The rule `A.intersectsArea('auto-placement-area-*') && A.NetName != 'GND'` disallows vias:
22 → 0 `items_not_allowed`, 177 → 175 routed.

Tests: a net-specific area rule (SIG is kept out, GND still crosses on F.Cu), no vias in a courtyard, router
probes against the direct area and courtyard tests on a grid (prefilters and bound selectors), and
`route_rule_warnings`, which routes with an area rule and checks `tracemaker drc` finds no disallowed item.

**Limits.**

- The per-net layer masks still come from position-independent rules alone. A later positional `ignore` rule
  that re-allows a layer in one area is not seen there, so the net stays off that layer (conservative).
- Search tests lattice disks. A diagonal step between two legal points can still clip an area corner; the
  exact check at commit rejects it and learns the cells.
- Cost-to-go fields and the global router do not see positional rules. The fields stay lower bounds; the
  global router only guides. (`tracemaker escape` applies them since §35.)
- Courtyard geometry has no deflation tolerance (§33). One track on threeboard is 1.25 µm into a courtyard by
  TraceMaker's test and outside it by KiCad's, so TraceMaker is the stricter of the two.

## 35. Escape analysis: outstanding pins and the board's rules (2026-10-09, D83)

**Before.** `tracemaker escape` (§12) searched every pin whose net has another pad. It ignored copper that
already joins the net, the per-net layer and via limits of custom rules (§27) and the positional disallow
rules the router now obeys (§34), and it always treated zone fills as fixed. On stripped CM5 it reported 18
dead pins. They sit in the hand layout's channels through fills that a refill would redraw: in a fair test on
the fork (5M then 30M work, KiCad-refilled DRC), `--soft-zones` routing connected 17 of the 18.

**What was built.**

- Obligations: only pins whose net the existing copper does not complete are searched (`pins`). Pins whose
  net is already one cluster (pads, tracks, vias and fills, with the router's connectivity) are counted as
  `satisfied`. With `--soft-zones` a fill of 1 mm² or more that no pad touches keeps its net outstanding: it
  is a plane target in the router's plan (§26), which connects one pad of the net to it. The test for that is
  the planner's own (`zone_fill_area`, `kPlaneTargetArea`).
- Rules: each pin's search uses its net's track layers and via permission (`track_allowed`, `via_allowed`, the
  hole-rule veto) and the positional rules on the track's copper at each lattice point and on the via. The
  fixed-copper code caches stay per class; rule verdicts are memoised per pin. A dead pin that escapes with
  the rules ignored is reported "walled in by custom disallow rules (it escapes without them)".
- Options as `route`: `--soft-zones` (fills do not block) and `--keep-vias-off-pads` / `--vias-off-pads-below`.
  `--flow` applies the same rules to its channel and via tests. Rule warnings are printed as `route` prints
  them.
- Output: the summary line names the analysis lattice; JSON adds per-part and total `satisfied` and a `domain`
  object (lattice, margin, window, zone and via options). `pins` and `dead` keep their meaning for
  `bench/run.py` and `bench/feasibility.py`.

"Dead" still means no escape on the analysis lattice inside its window. The breadth-first search is complete
there, but an off-lattice path can exist. A pin that escapes alone can still lose its channel to its
neighbours.

**Results.** Without rules and with fills hard, the 30 `quick`, 11 `mid` and seven of the eight `planes`
boards give the same dead pins as before. (The eighth, "sonde xilinx", has a space in its path that the
comparison script did not handle.) RoyalBlue54L-Feather has two pins whose nets are already complete; they
move from `pins` to `satisfied`.

| Board | Dead, fills hard | Dead, `--soft-zones` |
|---|---|---|
| CM5 (stripped, `bench/prepare_demos.py CM5_MINIMA_3`) | 18 of 340 | 0 |
| RoyalBlue54L-Feather | 19 of 236 | 2 |
| StickHub | 1 of 46 | 0 |
| plane_smd | 1 of 30 | 1 |

With §34's "no vias under ICs" rule, kitspace_d20's U8 exposed pad (pin 49) is "walled in by custom disallow
rules". The router reports the same pin boxed in.

**Limits.**

- One lattice (0.04 mm), the neck-down width and the smallest through via. Blind and micro vias, the per-run
  `--no-tracks-on` limits and the router's off-lattice escape rungs are not modelled.
- Satisfied means the net is complete. A pin whose cluster still has to reach another cluster is searched from
  its pad, through its own net's copper.

## 36. Zone refill in the engine (2026-10-09, D85)

**Before.** With `--soft-zones` the router cuts through fills and trusts the stale polygons for connectivity (§26).
KiCad refills before judging, and the refill undoes connections the router counted; the router neither saw nor
repaired that. Measured on the `planes` set at 3 M work units with `--soft-zones` (KiCad 10.0.3, unconnected items):

| Board | Router gap | KiCad, stale fills | `tracemaker drc`, stale | KiCad `--refill-zones` | `tracemaker drc`, KiCad's fills |
|---|--:|--:|--:|--:|--:|
| RoyalBlue54L-Feather | 52 | 52 | 52 | 63 | 63 |
| StickHub | 2 | 1 | 1 | 15 | 15 |
| complex_hierarchy | 1 | 1 | 1 | 17 | 17 |
| interf_u | 23 | 23 | 23 | 33 | 33 |
| multichannel_mixer | 0 | 0 | 0 | 4 | 4 |
| pic_programmer | 4 | 4 | 4 | 7 | 7 |
| plane_smd | 1 | 1 | 1 | 1 | 1 |
| sonde xilinx | 0 | 0 | 0 | 2 | 2 |

The engine's connectivity already agreed with KiCad's on all 16 boards (also routed with fills fixed); only the
fill polygons were missing. The last column uses KiCad's `ZONE_FILLER` fills with teardrop zones removed, which is
what `kicad-cli --refill-zones` does first: `ZONE_FILLER_TOOL::FillAllZones` calls
`TEARDROP_MANAGER::UpdateTeardrops` with a forced full update, so a teardrop whose track was deleted disappears (a
rebuilt teardrop joins a pad to a track that already touches it). What the refill broke: the GND pour split into
islands by new tracks (StickHub), through-hole pads cut off from their plane (interf_u, pic_programmer, sonde
xilinx), and tracks ending in a deleted teardrop (complex_hierarchy, RoyalBlue; also with fills fixed: 0 → 18).

**What was built**

| Part | What |
|---|---|
| `geom/clip` | Polygon union, difference, intersection, even-odd union, offsets and point tests over Clipper2 (int64, deterministic for a given input order); `fracture` joins holes to the outline by zero-width bridges, as KiCad writes `filled_polygon` |
| `drc::refill_zones` | Follows `ZONE_FILLER::fillCopperZone` per copper zone and layer, layers in parallel and zones by priority: outline within the board outline (not clipped when the outline does not close at 10 µm, as KiCad); thermal gaps around same-net pads with a thermal connection (pad, then footprint, then zone setting; `thru_hole_only` thermal for plated holes only; coincident pads once); every other-net pad, track, via, hole, copper graphic, board edge, pour keep-out and higher-priority zone of another net knocked out at the `RuleEngine` clearance + 0.5 µm; four spokes per thermal pad kept when their end lands in the fill after the minimum-width test or in another pad's spoke; minimum-width pruning (deflate and re-inflate by `min_thickness/2 − 1 µm`, blobs dropped); same-net higher-priority zones' areas removed; islands whose cluster holds no pad removed by `island_removal_mode`, unless every island of the zone is one. Teardrop zones lose their fill; a hatched zone is not redrawn: its stored fill is kept where the solid fill for the current copper still is (warning), so copper a refill knocks out carries no connection |
| Reader | Zone `connect_pads` mode, `min_thickness`, `thermal_gap`, `thermal_bridge_width`, `island_removal_mode`, `island_area_min`, hatch mode and uuid; pad and footprint `zone_connect`, pad thermal gap, width and angle. Copper layers with free names (`Gnd.Cu`, `Vcc.Cu` in KiCad 5 boards) get their canonical name from the ordinal; before, they were not copper at all |
| `tracemaker drc --refill-zones` | Judges the refilled board, like kicad-cli's flag; the fills are not written |
| Route with `--soft-zones` | Refills in memory after routing, reports `unconnected_after_refill` and a `refill` object in the summary, then routes what is unconnected once more with the refilled fills as fixed copper (pass 2, the same work budget as the first pass, within what is left of `--time`); the repair's copper is kept only if the count after refilling again is lower (rule 4). `refill.warnings` lists what the refill could not model. `--no-refill-repair` only counts. The exit code follows the count after the refill |
| Connectivity | `compute_connectivity` can test items against fills through the fill edge index (`geom::PolygonIndex`); the DRC and the refill use it, `drc --linear-zones` keeps the linear reference (ctest `drc_zone_index`, now on refilled boards too). A refilled keyboard (mechkeys LFK78, 478 islands) went from 39 s to 1.7 s |
| `bench/refill_parity.py` | Unconnected items per net, `tracemaker drc --refill-zones` against `kicad-cli pcb drc --refill-zones` |

**Results**

- **Parity.** The 16 routed `planes` boards above (soft and fixed fills): unconnected items equal KiCad's on all
  16. PCBench, 200 of the original boards (`raw.kicad_pcb`) with zones, evenly spaced in name order: the same unconnected items per
  net on 191. Eight of the nine others are KiCad 5 files whose zones share one id (`tstamp 0`): KiCad breaks
  priority ties by that id, and its own fills of those boards empty or misattribute zones (on OpenMPPT four zones
  fill alone but are empty together). The refill warns on such boards. The ninth has a `target` on Edge.Cuts,
  which the reader does not read. Engine refill and judge take 0.02-2 s per board, `kicad-cli` 1.4-8.7 s.
- **No DRC errors from the fills.** On the refilled `planes` boards `tracemaker drc` finds the same clearance and
  edge errors as KiCad and none on new fills.
- **Repair.** `planes`, 3 M work units, `--soft-zones`, KiCad after `--refill-zones`:

| Board | Soft 3 M | Soft 6 M | Soft 3 M + repair 3 M |
|---|--:|--:|--:|
| complex_hierarchy | 3 | 3 | 0 |
| RoyalBlue54L-Feather | 54 | 46 | 51 |
| multichannel_mixer | 4 | 4 | 3 |
| StickHub | 15 | 14 | 8 |
| sonde xilinx | 2 | 2 | 0 |
| pic_programmer | 7 | 7 | 4 |
| interf_u | 33 | 26 | 28 |
| plane_smd | 1 | 1 | 1 |
| Total | 119 | 103 | 95 |

  The engine's `unconnected_after_refill` equals KiCad's count on all eight. No board gained a DRC error
  (StickHub's `solder_mask_bridge` count moves between runs: doc 10 §4, judge noise). On RoyalBlue and interf_u more
  soft work beats the repair; the repair spends the same budget as the first pass whatever is left.
- **Unchanged elsewhere.** `quick` (30 boards) and the `planes` set with `--no-refill-repair` are byte-identical
  to `origin/main`. In `mid`, oskirby_logicbone changed: its six inner layers are named `Gnd1.Cu` … `Sig2.Cu`, so
  the router saw a two-layer board before; it now routes on eight, 966 → 936 of 1188 at 20 M work units (KiCad:
  completion 55.5 % → 49.5 %, no added errors). The other ten are byte-identical.

**Limits**

- Not modelled: KiCad's iterative refill (lower zones reclaim area from removed islands), corner smoothing,
  hatched fills, copper text knock-outs, net ties, courtyard and physical clearance rules, custom
  `zone_connection` / thermal rules (warned), Margin line widths, and the islands-outside-the-board test (fills
  are clipped to the outline instead).
- Fills are for judging only: the routed board still carries the stale fills (doc 08 asks for a refill before
  judging).
- The repair is one pass with the first pass's work budget and the rest of the time limit (none when the first
  pass used it up); no portfolio variant is chosen by its count after the refill.

### 36.1 Starved thermal reliefs (2026-10-26, D137)

"No board gained a DRC error" above holds for the engine's DRC, not for KiCad's `starved_thermal`, which the engine did not
check: on interf_u every soft-zone run at 3 M work added six (the October soak, `bench/records/test-campaign-2026-10/`). New
B.Cu tracks between the pins of DIP packages cut a GND pad's spokes off the pour, or left them in an island only that pad
reaches; the pad stays connected through F.Cu, so the unconnected count does not change.

- `drc::starved_thermals` follows KiCad 10's `DRC_TEST_PROVIDER_ZONE_CONNECTIONS` (D137 has the rules); `tracemaker drc` lists
  the pads. On the eight plane boards it finds KiCad's pads, plus one on interf_u that KiCad does not report.
- With `--soft-zones`, the starved pads the new copper caused are named in the log and counted in `refill.starved_thermals`.
  A thermal repair follows the refill repair: per starved pad, the nets whose new copper crosses its spoke lanes are routed
  again alone with the lanes kept out, kept only if fewer reliefs are starved and nothing more is unconnected (rule 4).
  Widening and stitching are judged on starved reliefs too.
- interf_u, 3 M work, `--soft-zones --si-rules`: KiCad `starved_thermal` 6 → 4, 26 unconnected either way, route time 15 → 76 s.
  The other seven plane boards are byte-identical. The four left are spokes into islands whose boundary does not cross the spokes.

## 38. Buses (2026-10-11, D91)

**Before.** The router knew pairs (§15) and single nets with a length rule, but not a group of nets that belong
together: a data or address bus, a parallel display interface. Its members were routed wherever the order put
them, each by its own cheapest path, so one took a via its neighbour did not need, one went round the other side of
a mounting hole, and their lengths differed by millimetres.

**Status: experimental.** The generated bus boards meet their skew limits, but six real boards routed slightly
fewer connections with the options on (957 → 952 at 100 M work, 886 → 853 at 20 M), and `--buses` groups some
indexed nets that are not a bus. The options stay opt-in until real boards gain from them.

**What was built** (off by default: without the options the output is byte-identical, `quick` 30/30).

| Part | What |
|---|---|
| Groups from the command line (`route/bus.cpp`, `bus_from_option`) | `--bus NAME=PATTERN`, repeatable. The pattern matches whole net names as KiCad writes them (sheet path included: `/D0`, `/MEM/DQ3`). `[N-M]` or `[N..M]` is an index range and matches any decimal number in it (`/D[0-15]`, zero-padded indices too); `*` and `?` are KiCad's net-class wildcards; everything else in a pattern with a range is literal (`A[[0-15]]` for nets named `A[0]`). A pattern without a range goes to KiCad's net-class matcher unchanged (`model::pattern_match`: wildcards, or a full regular expression, `/SPI_(SCK|MOSI)`). Members are ordered by natural sort (`D2` before `D10`); only nets with pads count; fewer than two is an error. A net named by two groups is routed with the first (warning) |
| Detection (`detect_buses`, `--buses`) | Nets whose names differ only in a trailing decimal index of at most four digits (`D0`, `A[3]`, `/MEM/DQ12`), four or more of them with pads on the same two components. One stem may give several groups (`DQ0-7` to one memory, `DQ8-15` to another: `STEM(REF-REF)`). KiCad's generated names (`Net-(…)`, `unconnected-…`) and names without a letter are never grouped. A detected group that shares a net with a `--bus` group is dropped. The groups are listed in the log before routing and in the summary |
| Skew limit (`bus_rule_skew`, `app::resolve_buses`) | A custom `skew` rule of the board applies to a group when every member matches one (the smallest maximum; `RuleEngine::net_constraint`, the call the pair code uses), e.g. `(rule "bus" (constraint skew (max 0.8mm)) (condition "A.NetClass == 'BUS'"))`. Rules marked `(within_diff_pairs)` do not count (the project reader now keeps such bracketed flags in `Constraint::items`). Otherwise `--bus-skew-mm X` gives the `--bus` groups a limit. With neither there is no length matching, only grouping: a limit is never invented, and detected groups get one from rules only |
| Bundles and lanes (`Router::Impl::order_buses`) | The connections of a group between the same two components form a bundle (the planner's spanning tree gives a fan-out or a fly-by chain one bundle per component pair). All of a bundle's connections are turned the same way round and ordered along the pad row at one end (the wider of its x and y extents), so neighbouring lanes are neighbouring pins and do not cross. A bundle is routed as one block, lane by lane from one side, at the place the router's order gave its first connection; with `--bus-first` before everything else (after `--first-nets`). Restarts keep the blocks together |
| Following (`route_bus_lane`, `bus_note`) | The first lane routed leads: it is an ordinary search. Each later lane is first searched inside a guide around the nearest lane already routed as a lane: cells within reach of that lane's tracks on the same layer, and on every layer around its vias and around the new lane's own pads; everything else is blocked (`bus_mode` 2 in `cell_cost`). The reach is the distance between the two lanes' pads (at most 5 mm) plus two track pitches and a via. So the lane runs beside its neighbour and can change layer only where the neighbour did. The search is the router's A* with its exact commit; it is cut off at four expansions per lattice point of the guide (at least 50,000), and a rejected commit is retried twice. The result is kept only if it has the neighbour's layers in the same order and as many vias, and its detour (length beyond the octilinear distance of its pads) exceeds the neighbour's by no more than half the pad distances plus 0.5 mm plus 2 % of the neighbour's length; otherwise it is taken back |
| Leaving the bus | A lane that cannot be routed that way is routed like any other connection (strict, escapes, neck-down, negotiation), with the guide as a preference only: a quarter pitch per step outside it. If it still has the neighbour's layers and vias it is a lane, and later lanes may follow it (this is how a bundle passes an obstacle on both sides); if not, it has left the bus: it stays routed and is reported, and no lane follows it. No connection stays unrouted for the sake of its group |
| Ripping | Nets outside the groups never rip a group's copper (as with `--first-nets`; `commit`); members rip each other as usual. A lane ripped is no lane any more. The via clean-up (`optimize_vias`, `lns_vias`) leaves lanes alone, since removing one member's vias would break the equality; smoothing keeps vias and layers and runs on them |
| Length matching (`tune_bus_skew`) | In the clean-up, per group with a limit: the members with every connection routed are measured as KiCad's `skew` check measures them (track length of the net plus the stackup height of each via between the layers it joins; `route/bus.hpp`, `via_heights`, `net_via_length`), and each one shorter than the longest by more than half the limit gets meanders up to between half the limit below the longest and the longest. It is the length-tuning code (`tune_net`, §15) with two additions for bus members, both off elsewhere: every track is tried, longest first (the lanes beside a member leave its longest track no room), and the last meander is cut to the length still missing (the fixed heights step by 0.5 mm, too coarse for a 0.5 mm limit). Each meander is checked exactly |
| Portfolio | Between variants with equal completion the one with fewer connections off their lanes wins, then vias and length as before (0 on both sides without buses) |
| Report | `--json`: a `buses` array, per group `name`, `source`, `members` (`net`, `routed`, `followed`, `length_mm`, `via_length_mm`, `vias`, `layers`; `length_mm` includes the vias), `routed`, `followed`, `left`, `reference_vias`, `reference_layers`, `vias_min`/`vias_max`, `length_min_mm`/`length_max_mm`, `skew_mm`, `skew_limit_mm`, `skew_source`, `within_skew`; and `bus_lanes` / `bus_left`, the router's own count of connections routed as lanes and off them. The array is measured on the board as written (`route::measure_bus`), not taken from the router's book-keeping |
| Measurement (`tracemaker buses BOARD [--bus …] [--buses] [--bus-skew-mm X] [--json F]`) | The same numbers for any routed board. A member is routed when all its pads are joined (the router's connectivity). The reference is the via count and layer set most routed members share (the first member's among equals); `followed` members have exactly that, `left` are routed otherwise. Length is what KiCad's skew check sums: tracks and arcs, plus per via the stackup between the outermost layers on which a track of the net ends in the via (outer copper in full, inner copper by half, as `BOARD_STACKUP::GetLayerDistance`; KiCad's default stackup when the board has none; nothing when the project turns "use height for length calculations" off). Skew is the longest minus the shortest routed member. Exit 4 when a group with a limit is over it or not completely routed |
| Events (doc 13) | `bus` (name, nets, per bundle), `bus_lane` (connection, net, `leader` / `followed` / `left`) and `bus_skew` (skew and limit after tuning) |

Work is counted as for every search (expansions and flood cells of the guided and the ordinary attempts); building
a guide and placing meanders are geometry and are not charged, like the pair legs' set-up and the existing tuning.
Nothing is random and no hash container is iterated: the same job gives the same bytes at any thread count
(`bus_route` test, 1, 2 and 4 threads).

**Fixtures.** There is no public bus benchmark. `bench/make_bus_boards.py OUT` writes seven small KiCad 10 boards
(s-expressions written directly, identifiers from a counter, so the bytes are the same everywhere) and a manifest
with each board's bus options; `bench/bus_eval.py --fixtures OUT` routes each without and with them at the same
budget, measures both written boards with `tracemaker buses` and judges both with KiCad.

| Board | What it is |
|---|---|
| p2p8 | 8 bits between two facing ICs (mirror-image pin columns) on two layers; a mounting hole and two capacitors stand in the channel and the ICs are offset. `--bus 'DATA=/D[0-7]' --bus-skew-mm 0.5` |
| p2p16 | 16 bits from an IC on the front to one on the back (footprint mirrored): every lane needs a via. Limit 1 mm |
| lcd | 12 bits from a QFP to a through-hole header on four layers; a rule area across the board takes no tracks or vias on the front layer. `--bus 'LCD=/LCD_D*'`, limit 1 mm |
| spi | SCK, MOSI, MISO from a controller to three devices in a column (four pads per net) on two layers. Limit 2 mm |
| flyby | 8 address lines from a controller through three memories in a row, four layers. Limit 0.25 mm |
| skewrule | p2p8 with a net class `BUS` and a `.kicad_dru` rule `skew (max 0.8mm)` on it; routed with `--buses` only |
| twist | p2p8 with the pin order reversed at one end, so every lane must cross every other. Not in the gate |

**Results** (one variant, `--work 20000000`, `--no-gpu`, KiCad 10.0.6 DRC; `bench/bus_eval.py`; "left" = routed
members off the group's reference vias and layers; skew as `tracemaker buses` measures it on the written board, via
height included).

| Board | Routed off → on | Vias per member off → on | Left off → on | Skew mm off → on (limit) | KiCad added errors off → on |
|---|---|---|---|---|---|
| p2p8 | 16 → 16 / 16 | 2–2 → 2–2 | 0 → 0 | 0.820 → 0.217 (0.5) | 0 → 0 |
| p2p16 | 24 → 24 / 24 | 1–1 → 1–1 | 0 → 0 | 2.665 → 0.289 (1) | 0 → 0 |
| lcd | 16 → 16 / 16 | 1–1 → 1–1 | 1 → 0 | 4.033 → 0.268 (1) | 0 → 0 |
| spi | 20 → 20 / 20 | 0–6 → 0–6 | 2 → 2 of 3 | 9.092 → 0.210 (2) | 0 → 0 |
| flyby | 34 → 34 / 34 | 0–2 → 0–4 | 1 → 1 of 8 | 0.560 → 0.063 (0.25) | 0 → 0 |
| skewrule | 16 → 16 / 16 | 0–2 → 2–2 | 2 → 0 | 3.946 → 0.214 (0.8, rule) | 6 → 0 |
| twist (not gated) | 16 → 16 / 16 | 2–2 → 2–2 | 0 → 0 | 9.263 → 0.347 (1) | 0 → 0 |

Every group is within its limit with the options and none without; completion is equal; where no member left, the
via count per member is equal (p2p8, p2p16, lcd, skewrule, twist). The six errors on skewrule without the options
are KiCad's own `skew_out_of_range` for the board's rule, so KiCad's judgement of the rule agrees with the
measurement on both rows. On spi and flyby members leave. On spi the lanes between two devices with the same pin
order must cross (SCK has to pass the MOSI and MISO pads of one device, MISO the SCK and MOSI pads of the next),
so they cannot all have the same vias unless every one hops. On flyby one member takes four vias in the router's
order and none with `--bus-first`; why was not examined. The members are matched in length all the same, vias
counted: on spi the member without vias gets 9 mm of meanders against the one with six. With a 2 mm `skew` rule
beside the routed spi board and a 0.25 mm one beside flyby, KiCad's DRC reports no `skew_out_of_range`; measured on
track length alone (as this was first built) the same check reported 2 and 7.

With `--bus-first` (same boards and budget): p2p8 0–0 vias per member (6 vias on the board instead of 20), skew
0.061; skewrule 0–0, 0.054; flyby 0–0, nobody left, 0.050; p2p16 and lcd unchanged; spi 0–6 with two left, 0.237;
twist 0–2 with two left, 0.300. All gated groups within their limits, no added errors. Routed first, a bus gets the
straight way across the channel; in the router's order the two power connections between the capacitors, which
cross the channel, are there before it, and all eight lanes hop over them with the same two vias each (as they do
without the options).

**Real boards** (information, not a gate; PCBench, `--buses`, one variant, no skew limit: none of these boards has
a skew rule). Six boards with memory buses, at 20 M and at 100 M work:

| Board | Groups (nets) | Routed off → on, 20 M | Routed off → on, 100 M | Bus nets routed / on the reference / left, 100 M off → on | Vias on bus nets, 100 M off → on |
|---|---|---|---|---|---|
| lattice-ice40-hx8kevb-sdram | 6 (38) | 92 → 81 / 115 | 115 → 110 | 38 / 25 / 13 → 37 / 26 / 11 | 39 → 39 |
| srambo_1 | 4 (34) | 114 → 114 / 132 | 122 → 127 | 26 / 20 / 6 → 34 / 20 / 14 | 37 → 49 |
| NRC2016_z80 | 4 (32) | 276 → 269 / 290 | 289 → 290 | 31 / 10 / 21 → 32 / 16 / 16 | 50 → 67 |
| NRC2016_banked_ram | 2 (23) | 120 → 121 / 148 | 133 → 129 | 14 / 5 / 9 → 14 / 6 / 8 | 36 → 20 |
| FlashProgrammer | 3 (20) | 141 → 139 / 141 | 141 → 141 | 20 / 15 / 5 → 20 / 16 / 4 | 10 → 5 |
| ice40_stm32_fsmc_test_pcb | 4 (35) | 143 → 129 / 183 | 157 → 155 | 21 / 14 / 7 → 21 / 15 / 6 | 30 → 22 |
| Total | 23 (182) | 886 → 853 / 1009 | 957 → 952 | 150 / 89 / 61 → 158 / 99 / 59 | 202 → 202 |

KiCad finds no added error on any of the 24 boards written. At 100 M the grouping is about neutral in completion
(three boards down by 2 to 5 connections, two up by 1 and 5) and moves ten more bus nets onto their group's vias
and layers; groups routed completely rise from 14 to 17 of 23, groups with equal vias per member from 1 to 5. At
20 M these boards are still in their first pass when the budget ends (hx8kevb: 12 M of the 20 M went into failed
strict searches without buses, 14 M with), and a bundle brings its long connections forward to where its first one
stood, so the budget ends earlier in the order: 33 connections fewer in all. Four large boards of the `mid` set
with detected buses (decelerator4030, Aleste-520EX, EEZ DIB MCU, sbc; 20 M) say little about buses: 301 → 281 of
1009, 1001 → 955 of 1616, 470 → 470 of 634 and 310 → 310 of 410 connections, no added errors, and the budget ends
before the buses are reached. On three of them no bus net is routed with or without the options (the last two have
the same connection and via counts in both runs); on Aleste-520EX 32 → 31 of 150 bus nets are, and four of its 24
groups completely in either run.

**Tried and dropped.**
- *Buses first by default.* Better on the fixtures (above), ruinous on dense boards at a fixed budget: the lanes out
  of a ball grid are the hardest connections, each failed strict attempt costs up to the per-search limit, and with
  all of them in front the four `mid` boards routed 11 / 1009, 40 / 1616, 11 / 634 and 1 / 410 connections at 20 M.
  It is `--bus-first` now, for boards where the buses are what matters.
- *Accepting any path found inside the guide* (with two pitches per step as the penalty afterwards): a lane then
  winds through the guide or hops over what is in its way rather than pass the mounting hole on its own side.
  p2p8's eight lanes came out at 25, 25, 25, 28 (with two vias), 37, 44, 49 and 54 mm, and the group at 23.6 mm of
  skew, since the short lanes had no room for that much meander. A limit of an eighth of the neighbour's length plus
  twice the pad distances changed nothing (each lane was only a little longer than the one before); the layer test,
  the detour limit and the quarter-pitch penalty did.
- *Ripping a group as a whole* when another net rips one lane, and *no protection at all* (six boards, 100 M): 936
  and 947 connections against 952 with protection, and 92 and 94 bus nets on their reference against 99.

**Limits.**
- Following is by neighbour, not by plan: the leader takes its own cheapest path, and nothing reserves room for the
  lanes behind it or picks the layer pattern that suits the whole bundle. A bundle whose lanes must cross (same pin
  order at both ends of a chain, reversed order) loses members or gives every lane the same pair of vias.
- "On the bus" in the report is the via count and the set of layers per net, measured on copper; the router's own
  test per connection also compares the order of the layers. For nets with several connections the two can differ.
- Length follows KiCad's skew check (tracks plus via height) but not its last details: pad-to-die lengths are not
  read, and KiCad shortens a track end inside a pad or a via (differences of a few micrometres on the fixtures). KiCad
  compares every net its rule matches; a group is compared within itself, so a rule matching more nets than the group
  can still fail in KiCad. The pair skew (§15) is still track length only.
- Meanders need room: a member squeezed between its neighbours and an obstacle stays short, and the group is then
  reported over its limit. There is no spreading of lanes to make room, and no limit in picoseconds.
- No pair-style coupling or fixed spacing between lanes; a group is not planned by the global router; `length` rules
  on a group are tuned per net as before, not as a group.
- Bus options are not in the Python bindings' keyword list (`RouteJob` carries them).
## 39. After-route passes: power widening, style metric, stitching vias (2026-10-11, D92)

Three things that happen after routing has finished. Each is its own small module in `src/passes/`, attached in
`app/route_job.cpp` after the soft-zone refill repair and before the board is written. All are off by default (the
style metric only measures), deterministic, and count their work in exact checks with a budget (`--pass-work`,
default 2 M per pass; wall time does not stop them). The two that change copper do it through the router's own
obstacle model (`route::Obstacles`, the check the router commits with), touch only copper of this run, and are
transactions (rule 4): the job counts unconnected items per net with and without the pass's result (after an
in-engine refill when fills are soft or vias were added) and drops the result if any net has more than before
(per net, so that a connection made in one net cannot hide one broken in another). Without the options the routed
board is byte-identical to before. On a board with `length` or `skew` rules, these passes and the soft-zone repairs are
also dropped when a net ends further outside such a rule than without them (§74, D173).

### 39.1 Power track widening (`--widen-power`)

**Which tracks, and how wide.** Nothing is invented: a track is widened only towards a width something stated.

| Source | Target | Applies to |
|---|---|---|
| Net class (`source: "net class"`) | The class's track width (raised to the board minimum) | New tracks narrower than that: the router's neck-down (§6, §14), on every net except coupled pairs |
| `--widen-net PATTERN=WIDTH_MM` (repeatable; KiCad wildcards on the net name) | The stated width | Every new track of the matching nets |
| Component rules (`--component-rules report`, `soft` or `on`) | The width a `width_for_current` rule computed (IPC-2221 from the rule's current, or its `min_width_mm`; doc 15 §16) | The nets the rule binds, as `synthetic_net_classes` gives them: instances at the apply threshold, nets in the Default class only |

The largest stated target of a net counts, and a stated target replaces the class width for that net, also when
it is narrower: the pass never widens beyond a stated target. Impedance widths are not targets (a
controlled-impedance track must not be wider than computed either), and the halves of coupled pairs
(`--diff-pairs`, USB pairs from component rules) are skipped: they were routed at their pair width on purpose.
With `--component-rules on` the computed widths are already the nets' class widths, so the first row restores
whatever the router had to neck.

**Method.** Per track, in commit order, nets with a stated target first. The candidates are the goal and seven
evenly spaced widths below it, down to (not including) the track's own width, rounded down to a micrometre; the
widest whose `segment_state` is free against everything else is kept and entered in the obstacle model at once, so
later tracks are checked against it. "Everything" is what the router checks: other nets' copper at the pair's
clearance, holes, the board edge, keep-outs, mask openings, custom rules (positional `disallow`, a rule's maximum
`track_width` caps the goal), and the neighbours of the net's own pads. No other copper is moved or narrowed in
this version, so a track in a tight channel simply stays as it is.

**Junctions.**

- *Wide meets narrow.* Tracks are stadium shapes: both keep their round caps at the shared end point, the copper
  stays joined, and the wide cap is part of what the exact check tested. No taper is added.
- *Via.* A track that ends on a via of its net (at the via's centre, on a layer the via spans) is widened to the
  via's diameter at most, so the track never sticks out around the via.
- *Pad.* A track that ends inside a pad of its net is widened to the pad's smaller side at most: the neck stays at
  the pin, as a designer draws it, and the wide copper starts at the first bend or junction away from it. Such a
  track counts as "at target" in the report when it reaches that size.
- Locked tracks and every track that was on the board before the run keep their width.

**Report.** One log line per widened net and a `widen` object in the JSON summary: per net the target and its
source, tracks below the target, tracks widened, tracks at target, widened length, and the length at each width
before and after (`before_mm_by_width`, `after_mm_by_width`); in total the checks done and whether the result was
kept.

**Limits.** One width per track as the router cut it: a long track with one tight spot stays narrow along its
whole length (splitting a track at the obstacle is not done). Tracks are not moved to make room. A custom rule's
maximum `track_width` caps what this pass does (`RuleEngine::track_width` returns it, and the in-engine DRC reports
tracks above it); the router itself still routes at the class width where such a rule asks for less. Inner-layer
widths from IPC-2221 (wider than outer) are reported by the component rules but the pass uses the one width a net
class holds. With `--soft-zones` the widened tracks are judged like the routing itself, after a refill.

### 39.2 Style metric

How tidy the copper is. It only measures: nothing in the router or the clean-up optimises it yet. Counts and
angles are integer arithmetic on nanometres (cross and dot products); lengths are each segment's `hypot` rounded
to the nanometre and summed as integers. Nothing depends on the order of the input or on threads, so the numbers
are the same at every thread count.

A **connection** is copper of one net between two ends; an end is a pad of the net, a junction (three or more
track ends, or a track end on the middle of another track) or a loose end. A via with exactly two track ends is
passed through. Collinear pieces of one width are joined first (the router commits a straight run as several
steps), so a **segment** is a maximal straight run.

| Measure | Definition |
|---|---|
| `bends`, `bends_per_connection` | Direction changes between consecutive segments on one layer (not across a via, not at an arc) |
| `acute_angles` | Bends where the two segments enclose less than 90° (the direction turns by more than 90°) |
| `stair_steps` | Maximal runs of three or more consecutive segments on one layer, each shorter than four track widths, whose bends turn alternately left and right. A single Z-shaped jog (two short segments) is not one |
| `short_segments` | Segments shorter than their own width |
| `off_angle_segments` | Segments more than 0.1° away from the eight octilinear directions |
| `detour_ratio` | Copper length over the shortest octilinear path between the connection's ends (max + (√2 − 1) · min of the two offsets); per board the two sums are divided (`detour_length_mm`, `detour_octile_mm`), closed loops excluded |
| `long_detours` | Connections longer than 1.5 times that path |
| `arcs`, `vias`, `segments`, `connections`, `length_mm` | Counts; arcs are measured by their length and not judged for bends or angles |

The patterns follow what tscircuit's open-source linters flag (`pcb-trace-linter`: segments off the 45°
directions; `check-ugly-traces`: removable jogs and off-angle segments; both MIT). They were read for which
patterns to count; no code was taken.

**Where.** `passes::measure_style` runs on the new copper of every route job: the JSON summary has a `style`
object. `tracemaker style BOARD [--json FILE] [--connections]` measures every track, arc and via of any board
(Freerouting's output, a designer's routing); on a board that had no tracks before routing both give the same
numbers. `bench/run.py` records `style` per board, `style_ref` for the fixture's own routing where it has one
(PCBench `processed.kicad_pcb`), and the totals in `summary.json` and `report.md`; `bench/compare_runs.py` lists
the boards whose metric changed. Informational everywhere, never a gate.

**Does it tell routings apart?** `quick` set, 1 M work units, `--variants 1`: TraceMaker's new copper against the
boards' reference routing (all 30 have one). TraceMaker routed 89.2 % of the connections on average at this
budget, the references are complete and include the copper of poured nets, so the counts are not for the same
copper; the per-connection figures and the ratios are comparable.

| Routing | Connections | Bends per connection | Acute angles | Stair-steps | Short segments | Off-angle segments | Detour ratio | Long detours |
|---|--:|--:|--:|--:|--:|--:|--:|--:|
| TraceMaker | 2,447 | 0.62 | 0 | 29 | 268 | 409 | 1.031 | 23 |
| Reference routing | 3,568 | 1.23 | 75 | 209 | 1,673 | 599 | 1.103 | 67 |

Per board (TraceMaker / reference), the first eight of the set:

| Board | Bends per connection | Acute | Stair-steps | Short segments | Off-angle | Detour ratio |
|---|--:|--:|--:|--:|--:|--:|
| 655_testboard | 0.87 / 1.96 | 0 / 4 | 0 / 42 | 11 / 284 | 5 / 109 | 1.094 / 1.233 |
| C-BISCUIT_buck-reg-5v | 0.43 / 0.85 | 0 / 0 | 0 / 1 | 8 / 26 | 5 / 0 | 1.031 / 1.039 |
| CubeSAT-Reaction-Wheel_Edison_Motor_Servo | 1.00 / 2.75 | 0 / 0 | 0 / 0 | 0 / 0 | 0 / 0 | 1.000 / 1.065 |
| Dekada_dekada_TopoR_curves | 0.23 / 1.62 | 0 / 64 | 0 / 105 | 45 / 556 | 0 / 402 | 1.015 / 1.003 |
| ESP8266-MQTT-battery-monitor-hw_battery-monitor | 0.25 / 1.05 | 0 / 0 | 0 / 4 | 22 / 33 | 38 / 7 | 1.010 / 1.090 |
| HES-V2__autosave-hes | 0.51 / 0.83 | 0 / 0 | 0 / 0 | 1 / 4 | 0 / 5 | 1.002 / 1.043 |
| Hangul-Clock_Hangul | 0.80 / 1.60 | 0 / 0 | 0 / 12 | 0 / 86 | 16 / 0 | 1.000 / 1.118 |
| Hardware_Playground_rpi_zero_ws2812 | 0.61 / 0.70 | 0 / 0 | 0 / 2 | 7 / 70 | 4 / 1 | 1.018 / 1.031 |

The metric separates them: the any-angle TopoR board stands out in off-angle and short segments, hand routing has
about twice the bends per connection, and TraceMaker's own weak spots show too (409 off-angle segments, the
off-lattice pad entries of §5, and 29 stair-steps, 27 of them on one board). Widths matter to two measures: after
`--widen-power` the same polylines have more short segments and stair-steps, because both are counted in track
widths.

**Limits.** A T-junction on the middle of a track ends the incoming connection but does not split the track it
lands on. Connections are pieces between junctions, so a net's detour is judged piece by piece, not pad to pad
along the whole tree. The metric says nothing about spacing, symmetry or how pairs look.

### 39.3 Stitching vias (`--stitch-vias planes|return|all`)

Vias of an existing net, added where they tie that net's copper on two or more layers together. Two uses:

- **Plane stitching** (`planes`): for every net with solid fills on two or more layers, a via at each site of a
  grid (`--stitch-pitch`, default 5.08 mm, the catalogue's `general_high_speed.stitch_via_within_mm`; one grid for
  the board, anchored half a pitch inside the outline's bounding-box corner) where the via's pad lies wholly inside
  that net's fill on at least two layers. A site with a via or plated through-hole pad of the net within half a
  pitch is already tied and gets none.
- **Return-path stitching** (`return`): every via of a signal that needs a reference plane wants a via or plated
  pad of the plane's net within a distance, centre to centre. Signals come from component rules of kind
  `reference_plane` (doc 15 §4; with `--component-rules report`, `soft` or `on`, instances at the apply threshold:
  the nets of the rule's roles, the plane net from the rule's `plane_net`, by role or by name, default GND) and
  from `--stitch-return PATTERN=PLANE_NET`. The distance is `--stitch-distance`, else the rule's `stitch_via_mm`,
  else the catalogue's 5.08 mm. For a signal via without one, candidate sites on rings around it are tried,
  nearest first (16 directions, ring spacing half a via, positions on whole micrometres); the first site that
  passes is used. The same two-layer condition holds: a return via ties planes together, so a board with the
  plane net on one layer only gets none, and the via is reported as unstitched.

**Which fills.** The fills stored in the file may be older than the routing. The pass refills the zones in the
engine for the routed board (§36) and places against those; hatched zones are left out (the refill does not
redraw them).

**What a site must pass.**

1. The router's exact check for a through via of the net's class size (`via_state`, 10 µm clearer than the rules
   ask), against every pad, track, via, hole, board edge, keep-out, mask opening and custom rule. Surface-mount
   pads of any net, the via's own included, count as obstacles: a stitching via is never a via in pad. Copper
   text is in the obstacle model as an estimated box per line, not as KiCad's glyphs, so stitching vias keep
   0.25 mm more than the clearance from those boxes (a grid via beside the text `JTAG_EN` on
   kit-dev-coldfire-xilinx_5213 was 0.139 mm from a glyph where 0.15 mm is required).
2. Other nets' fills. A through via may pass through another net's plane on a layer in between, as every via on a
   multilayer board does, but only through the middle of it: the hole a refill will cut (via radius + the largest
   clearance + 10 µm) plus the zone's minimum width as a web must lie wholly inside the fill, away from every edge
   of it (outline, other knock-outs, thermal gaps). So the hole cannot cut the fill into islands, sever a spoke or
   leave a sliver. A fill the via neither clears completely nor sits in the middle of blocks the site, and so does
   any hatched fill within reach. New vias keep two knock-outs and a web apart, so their holes never merge. The
   web is the largest minimum width of any zone on the board (at least 0.25 mm): the refill prunes copper narrower
   than a zone's minimum width, and with a fixed 0.25 mm web a 1.4 mm grid through a plane with a 0.5 mm minimum
   width left that plane in loose pieces between the holes, which the refill dropped as islands (KiCad: 270 of
   495 mm² gone where the 164 holes account for 130; no DRC item, no unconnected item).
3. After all sites: a second refill with the vias. A via stays only if its own net's fill overlaps it on at least
   two layers (KiCad joins a via to its net's zone solidly, without thermal relief). If a zone of another net has
   more pieces than before, the whole pass is withdrawn. A stitched net's own zone may gain a piece: an island the
   refill used to drop, now tied to its net by a via.
4. The job's transaction: unconnected items per net after a refill, with and without the vias.

The vias are written with `(free yes)`, so KiCad keeps their net although no track touches them.

**Report.** `stitch` in the JSON summary and log lines: vias per net and purpose, grid sites (in overlapping
fills, already tied, blocked), vias dropped by the second refill, and per signal net its vias and how many have a
plane via within the distance before and after.

**The `reference_plane` rule.** `crules::evaluate` still reports rules of this kind as not applied (the
no-split-crossing part needs plane-coverage checks, doc 15 P4). The stitching part is satisfied and measured here,
per rule instance, as `return_paths` rows with `source` naming the rule and its anchor; it is not fed back into the
component-rule report.

**Limits.** Through vias only. The containment tests walk every edge of the fill a site lies in (no index), which
is the pass's main cost on boards with large fills. Fill outlines contain the zero-width bridges that join holes
to the outline (§36), and a site on such a bridge is refused although the copper is solid there. Signal vias in
dense areas often have no legal site nearby and stay unstitched. Return-path sites are not chosen for the
smallest loop beyond "nearest ring first". The written board keeps its old fills, as with `--soft-zones`: refill
before fabrication output. Every via through another net's plane takes its knock-out out of that plane: at a
tight pitch that adds up (a 1 mm grid took 11 % of the +3.3 V plane of kit-dev-coldfire-xilinx_5213), and nothing
limits it but the pitch. A stitching via beside a teardrop of another net is legal against the pad and the track;
KiCad's refill then cuts the teardrop back around the via (measured on a generated board: no DRC item, the
teardrop's fill 6 to 12 % smaller).

**Status of return-path stitching.** The explicit form (`--stitch-return`) is tested like plane stitching. The
form driven by `reference_plane` rules shares all of its placement code, but on real boards it has placed one via
so far (see §39.4): treat it as experimental until a board set with unstitched high-speed vias exists.

### 39.4 Gates and tests

Measured on 2026-10-11 with `bench/passes_gate.py`: every board is routed twice at the same work budget
(`--variants 1 --no-gpu`), without and with the pass options, and `kicad-cli pcb drc --severity-all
--all-track-errors` (KiCad 10.0.6) judges both. A board passes when the second report has no additional
violation of any type or severity, no additional unconnected item, and the same connections routed.

**Widening.** PCBench boards have no project file; their widths come from the net classes stored in the KiCad 5
board. Boards with necked power nets were found by routing 220 PCBench boards (drawn at random with seed 3 from
those under 400 kB) with `--widen-power` and keeping those where a net with a supply-like name had tracks below
its class width: 16 boards.

| Run | Boards | Pass options | Boards widened | Tracks | Length | Added violations | Unconnected |
|---|--:|---|--:|--:|--:|--:|---|
| `widen-necked` (those 16, 1 M work) | 16 | `--widen-power` | 16 | 144 | 231.7 mm | 0 | equal on all |
| `widen-quick` (`quick` set, 1 M work) | 30 | `--widen-power` and a 0.5 mm target for `GND*`, `+*`, `VCC*`, `VDD*`, `VBUS*`, `VIN*` | 26 | 2,023 | 5,699.6 mm | 0 | equal on all |
| `widen-planes` (`planes` set without RoyalBlue, 3 M work, `--refill`) | 7 | the same | 6 | 274 | 415.3 mm | 0 | equal on all |

The four `quick` boards and the one `planes` board without a widened track have no new track of a matching net
below its target that had room.

**Stitching.** PCBench fixtures carry no zones, so the boards are KiCad demo projects with a net poured on two or
more layers, routing stripped (`bench/prepare_demos.py`), 3 M work, judged with `--refill`. `via_dangling` is
KiCad's item for a via that is not connected or connected on one layer only.

| Board | Layers | `--stitch-vias planes`: vias added | Sites: in fills / tied / blocked | Added violations | Unconnected | `via_dangling` |
|---|--:|--:|---|--:|---|---|
| StickHub | 2 | 1 | 7 / 3 / 3 | 0 | 29 → 29 | 0 → 0 |
| multichannel_mixer | 2 | 210 | 212 / 1 / 1 | 0 | 10 → 10 | 0 → 0 |
| RoyalBlue54L-Feather | 8 | 12 | 61 / 4 / 45 | 0 | 146 → 146 | 0 → 0 |
| kit-dev-coldfire-xilinx_5213 | 4 | 106 | 257 / 14 / 137 | 0 | 451 → 451 | 0 → 0 |
| tinytapeout-demo | 4 | 137 | 255 / 93 / 25 | 0 | 214 → 214 | 0 → 0 |
| CM5_MINIMA_3 | 6 | 19 | 83 / 13 / 51 | 0 | 123 → 123 | 0 → 0 |
| One-Air-Max | 4 | 93 | 215 / 22 / 100 | 0 (one `isolated_copper` warning fewer) | 147 → 147 | 0 → 0 |
| complex_hierarchy | 2 | 0 | 0 / 0 / 0 | 0 | 3 → 3 | 0 → 0 |

Seven boards got vias; no via was dropped by the second refill. complex_hierarchy's two-layer pours are too small
to hold a 5.08 mm grid site. (The router completes few connections on the large boards at this budget and without
`--soft-zones`; the stitching is judged on whatever was routed.)

Return-path stitching, the same boards and budget, `--stitch-vias return --stitch-return '*=GND'` (every net as a
signal, to have vias to stitch), distance 5.08 mm:

| Board | Signal vias | Unstitched before → after | Vias added | Added violations | Unconnected | `via_dangling` |
|---|--:|---|--:|--:|---|---|
| StickHub | 12 | 1 → 0 | 1 | 0 | 29 → 29 | 0 → 0 |
| multichannel_mixer | 9 | 9 → 4 | 5 | 0 | 10 → 10 | 0 → 0 |
| tinytapeout-demo | 18 | 1 → 0 | 1 | 0 | 214 → 214 | 0 → 0 |
| One-Air-Max | 46 | 34 → 19 | 11 | 0 | 147 → 147 | 0 → 0 |
| kit-dev-coldfire-xilinx_5213, CM5_MINIMA_3 | 0 | – | 0 | 0 | equal | 0 → 0, 0 → 0 |

Driven by the `reference_plane` rule (`--component-rules report --stitch-vias return`): on the stripped boards the
router brings the USB pairs in without vias, so there is nothing to stitch. On the designers' own routings (the
unstripped demo boards, where the pass only adds vias) USB2-09 binds D+/D- on StickHub, CM5_MINIMA_3,
RoyalBlue54L-Feather and One-Air-Max; at the catalogue's 5.08 mm every bound via already has a GND via in reach
except one on One-Air-Max (`/USB_D+`), which the pass stitches (1 → 0 unstitched, KiCad: nothing added). At 3 mm
and 1.5 mm the unstitched vias on StickHub (2 at 1.5 mm), CM5_MINIMA_3 (4 at 1.5 mm, 1 at 3 mm) and One-Air-Max
(2) have no legal site that close and stay unstitched; KiCad's reports are unchanged. That one via is all the
evidence there is for the rule-driven path on real boards.

**Second sample (review of the passes, same day, same judge; unconnected counts and violation counts per type
and severity compared).**

- Widening: 48 other PCBench boards (drawn with another seed from those under 500 kB, none from `quick` or the
  16 above), 1 M work, targets of 0.5 to 0.8 mm for supply-like names: 40 boards widened, 3,466 tracks,
  5,852.2 mm; nothing added, unconnected equal on all.
- Widening under custom rules: ten `quick` boards with a generated `.kicad_dru` (a wider clearance for tracks of
  0.4 mm and more, `track_width (max 0.45mm)` on B.Cu, `disallow track` above 0.7 mm), 0.8 mm targets: 865
  tracks widened, nothing added. Before `RuleEngine::track_width` returned a rule's maximum, the same run added
  96 `track_width` errors on eight of the boards.
- Plane stitching on the designers' own routing (the unstripped demo boards, where the pass only adds vias), at
  2 mm and 1 mm pitch: kit-dev-coldfire-xilinx_5213 251 and 491 vias, One-Air-Max 106 and 276, tinytapeout-demo
  229 and 465, CM5_MINIMA_3 6 and 12, RoyalBlue54L-Feather 6 and 7; nothing added, unconnected equal. Fill
  pieces per net and layer after KiCad's refill change only for the stitched nets (islands now tied), and other
  nets' planes lose the holes only (kit-dev at 1 mm: +3.3 V on In2.Cu, one piece before and after, 10,757.8 to
  9,536.1 mm²).
- The two largest demo boards, with their own `.kicad_dru`, designers' routing: jetson-agx-thor-baseboard
  (10 layers) 8 vias at 5.08 mm and 34 at 2 mm, vme-wren (12 layers, one hatched zone) 16 and 194; nothing added
  (222 and 446 items before and after), unconnected 0 → 0. KiCad's `length_out_of_range` figures on vme-wren
  differ by some hundredths of a millimetre between two runs on the same file, so those items are compared by
  count.
- Return-path stitching with `--stitch-return '*=GND' --stitch-distance 1.5` on the same designers' boards and
  StickHub: 103 vias added over six boards (79 on tinytapeout-demo, 19 on One-Air-Max), nothing added.
  `--component-rules report --stitch-vias return --stitch-distance 2`: six bound vias without a GND via in
  reach (One-Air-Max 2, CM5_MINIMA_3 4), none with a legal site, no via added.
- Stripped boards routed with `--soft-zones` at 3 M work, then all passes together (2 mm pitch, `'*=GND'`,
  0.5 mm targets), six boards: nothing added, unconnected equal.

**Shared.** `quick`, 1 M work, `--variants 1 --no-gpu`, no new option: all 30 routed boards byte-identical to the
baseline binary of unmodified main (`compare_runs.py --expect-identical`, the baseline run made before the style
metric existed compares without errors); `summary.json` carries `style`, `style_ref` and `style_same_boards`.

Tests: `tests/test_passes.cpp` (21 cases: each style pattern on hand-made polylines, order independence; a
channel that fits 0.8 mm but not 1.2 mm, a track with no room, a junction, a via limit, locked tracks, pairs,
neck-down restored, the work budget, a custom rule's maximum width; the expected grid in a two-layer overlap, an
obstacle and a keep-out removing exactly their sites, a site inside another net's clearance, a via through the
middle of another net's plane but not its edge, holes through a plane with a wide minimum width, the margin from
copper text, nothing without overlapping fills, return-path vias) and the ctest `after_route_passes`
(`tests/integration/after_route_passes.py`: the three passes through the command line on generated boards, style
equal at 1 and 3 threads and equal to `tracemaker style`, KiCad's verdict on the stitched board when kicad-cli is
there).

## 40. Dense breakouts: limits, portfolio extras and the experiments that did not help (M14, 2026-10-11, D94, D95)

Measured on tscircuit's BGA breakout sets (doc 10 §8, doc 16 §10); this section records what the router now does and what the
hidden options are.

- **Defaults.** `max_rips_per_connection` 40 and `max_passes` 40 (were 8 and 12): negotiation on a dense breakout ends because a
  connection reached its rip limit, not because the budget ended. 33 % → 54 % clean on the srj19 gap boards at 50 M work.
- **Budget accounting.** `--work` counts search expansions *and* reachability flood cells (1:1). On a 60-connection two-layer
  breakout at 10 M the strict first pass and its floods use all of it (9.5 M of 10 M), so negotiation never runs; read a result at
  10 M as "first pass only".
- **Portfolio beyond eight.** `--variants N` (N > 8, up to 64) adds seeded variants: fast bends, jittered order (every fourth
  shortest-first), via cost × {0.4, 1, 2.5}, crossing cost × {0.5, 1, 2}, escape plan on even indices, `--package-pen 3` on odd ones.
- **`--package-pen P`.** Inside the pad box of a footprint with at least 30 SMD pads on one layer, tracks on that layer cost P
  pitches more per lattice step, so an escape takes a dog-bone via early. srj20 gap, 30 M: 13 → 17 clean of 57 at P = 4, 10 at 8.
- **Hidden experiment options** (results in doc 16 §10; none helps): `--guide FILE`, `--guide-pen`, `--guide-radius` (per-connection
  preferred paths; a hard search inside the guide first, cut off at a few expansions per cell, then the usual search with a mild
  preference), `--layer-assign`, `--order 3`, `--lns-open N`, `--no-strict-first`, `--max-victims`, `--soft-growth`,
  `--history-weight`, `--max-rips`, `--max-passes`, `--max-restarts`, `--soft-cost-mm`.
- **GPU.** The cost-to-go fields give the identical result 1.7× faster for one board alone (35.7 s → 20.7 s, sample 13 at 20 M); with
  twelve boards routed in parallel they are slower (contention), so the benchmark runs use `--no-gpu`.
- **`--layer-dir-pen P`, `--layer-dir-swap`** (D98). Orthogonal steps against the layer's preferred direction (even layers horizontal, odd
  vertical) cost P pitches; diagonals are free. Automatic (P = 0.3, with `--package-pen 3`) on a breakout board: two copper layers and at least 70 %
  of the connections with an end on a ball-grid-like package (at least 30 same-layer SMD pads on at least 5 × 5 distinct positions, 40 % of the grid filled). Negative values mean "automatic at that strength" (the seeded
  portfolio variants use −0.3, −0.6, −1.01). Elsewhere the penalties cost completion (quick 89.2 → 86.8 %), so they stay off.
  Directions by layer name and a penalty for 45-degree steps: `--layer-dir`, `--layer-diag-pen` (§73, D174).
- **Portfolio extras** (variants 9 and up) now vary the direction strength {0.3, 0.6, 1.0} and swap the directions on every fifth.
- **More hidden options, measured and not useful:** `--polish F` (reserve a budget share for rebuilding the open connections of the best state),
  `--layer-assign-angle`, `--heuristic-weight` above 1 (weighted A*: 4 % clean at 1.5), `--lns-open`.

## 41. Negotiation as transactions, the breakout profile and portfolio rounds (M15, 2026-10-11, D99–D101)

Measured on tscircuit's BGA breakout sets (doc 16 §12). Everything here is automatic on a *breakout board* (D98: two copper layers, at
least 70 % of the connections with an end on a ball-grid-like package) and off elsewhere, so `quick` and `mid` are unchanged.

- **Transactions (`--txn 1`, D99).** `txn_try` runs a negotiated search for a connection with a log of the victims it rips. The victims
  are then routed again strictly, one after the other (no ripping); the route is kept if no more victims are lost than the route gained
  (`--txn 2`: strictly more), or with probability exp(−k/T) for a net loss of k (`--txn-temp T`, default 1.5 on breakout boards; seeded
  counter-based draws), else a snapshot of every connection's copper, flags and rip counts is restored (`txn_capture`/`txn_restore`) and
  history keeps what the failed attempt learned. A route without victims is kept at once. Pairs and buses are not run as transactions.
  Hidden options that did not help: `--txn-depth` (nested transactions for victims that cannot re-route), `--txn-orders` (several victim
  orders), `--txn-cap`, `--txn-cool`, `--tidy`, `--stall-passes`.
- **Reachability floods and the budget (`--reach-check 2`, `--flood-work-pct 25`).** A flood cell counts a quarter of an expansion against
  `--work` on breakout boards (it costs far less time); elsewhere the charge stays 1:1 (the work-profile identity
  `expansions + flood cells = charged work` holds only at 100 %).
- **Fields (`--field-prefill 1`, `--field-cache-mb 512`).** The fixed-copper cache of a net class is filled for the whole board before its
  first cost-to-go field (boards up to 4 M lattice cells); a field is then a function of (window, target cells, costs) and is kept; a hit
  needs byte-identical inputs. Identical copper with and without the cache (test), 38 % less wall time on a transaction run.
- **`--breakout-portfolio`, `--rounds R` (D101).** See doc 16 §12.
- **Warm start.** `RouterOptions::warm` (the `conn_routes` of a result) starts a run with those routes in place, matched by the two pads of each
  connection; negotiation begins at once (no strict first pass).

### 41.1 Saved state and resume (D102)

With `--round-work`/`--rounds`, `--state-out F` writes the best routes after each round (text: `S rounds routed`, then `R pad_a pad_b nt nv` with its `T`/`V` lines); `--state-in F` loads them as the warm start, so a run that ran out of time continues where it stopped. `bench/run.py --resume-run NAME` does this per board from `bench/results/NAME/boards/<board>.kicad_pcb.state`.

### 41.2 Clearance continuation (`--ramp-from`, `--state-recheck`; D103)

A homotopy on the design rules. `--ramp-from C0 --ramp-step S` (portfolio with `--round-work`) first routes under rules whose clearances (every net class and the board minimum) are lowered by `c_board - C0`, then raises them by S per stage until they are the board's own; each stage runs rounds until the board is complete or `--ramp-rounds` rounds in a row (default 2) routed no more than the best round of the stage, and hands its routes on as the warm start of the next stage. Only routes that are legal under the next stage's rules are taken over (`--state-recheck`, implied by the ramp; also usable with `--state-in` for a state saved under other rules): the saved routes legal against the fixed copper are put in together, their conflicts are collected from the obstacle index's owner lists, and the route with most conflicts is dropped until none is left (greedy vertex cover); each remaining route then passes the strict exact check once more. The last stage always runs under the board's rules, and if time or rounds run out before it a final round with no search budget keeps what is legal, so the output never violates the real rules. A relaxed stage always writes `--state-out`, the final stage only when it does not lose routes. Stage lines go to stderr (`ramp stage k/n (clearance -d mm): r of c routed`).

### 41.3 Relax, route, legalise (`--legalize`, `--warm-pcb`, `--relax`; D104)

`route/legalize.{hpp,cpp}`. The lattice router puts every track on a lattice point (0.035 mm for 0.12 mm tracks with 0.1 mm clearance) and cannot move a committed route, so it cannot use the room between tracks that a continuous layout would have; a board that is complete under looser rules usually has the *topology* of a legal board under the real ones. `legalize_routes` takes the routes of a warm start and moves their vertices (tracks and vias merged by net and position; ends at the centre of their own pad stay; a via in its own pad stays inside it; the board outline and the trust box of 0.25 mm bound every move) until every pair of copper items of different nets is at least the clearance of their classes apart (track-track and track-via by endpoint-to-segment distances, pads as their bounding rectangles or circles with the four corners against the segments, via-via also by hole gap, fixed tracks and vias of the board as fixed vertices). Each pair that is too close pushes the vertices involved along its normal by the missing distance, weighted as in position-based dynamics; sweeps run until nothing is closer than the rule minus 3 µm or 300 sweeps are done. The warm start then keeps the largest conflict-free subset of the routes that pass the strict exact check, and the portfolio routes the rest.

- `--warm-pcb FILE` starts from the tracks and vias of a routed board (nets with one connection take all of theirs); `--legalize` legalises every warm start (also `--state-in` and the ramp's stage hand-over); `--relax` = `--ramp-from 0.6 c --ramp-step 0.2 c --ramp-rounds 3 --ramp-cycle 2 --ramp-stall 2 --legalize` with `--round-work 20000000 --rounds 200` unless given: stage 1 routes under 60 % of the clearance, the solution is legalised to 80 %, routed again for what is missing, legalised to 100 %, and when the real rules stall for two rounds the run goes back two stages and climbs again, returning the best result under the real rules.
- Vertices end off the lattice and off 45° multiples; track lengths grow by the small moves (at most 0.3 mm). Zones, keep-outs, mounting holes and custom `.kicad_dru` clearances are not constraints of the legaliser; they are caught by the exact check that follows, which drops the routes involved. A projection step is a heuristic: it can leave pairs too close (3-9 on the hard boards), never an illegal result.
- Pads are what they are (D159, §67): a pad at an angle that is not a multiple of 90° is a rotated rectangle, an oval or a rounded rectangle is a rectangle grown by its corner radius. Until D159 they were the bounding boxes of sharp rectangles, which made up most of the "pairs too close" on boards with such pads and cost a third of the relaxed routes at each hand-over.
- Prototype with a linear-programming step (sequential LP with a trust region, HiGHS, minimum total movement, scratchpad only) on the six stuck boards: 071, 039, 104 legal in one or two iterations, 103/048/072 with 3/6/11 pairs left; projection: 071, 104 legal, 039/103/048/072 with 2/5/4/9 left. Both turn a 0.06 mm solution (about 800-1000 pairs too close at 0.10 mm) into one with a handful left.

## 42. Reference-return audit of high-speed nets (issue #7, 2026-10-14, D114)

**Problem.** KiCad's DRC does not know whether a fast trace has continuous copper under it. A dogbone escape punches antipads through the reference
pour, a plane can be split, a layer change can come without a nearby stitch: the signal is DRC-clean and its return current still walks around the void,
which grows the loop area and raises the inductance. The actionable question is per net: does this trace have copper under it, and if not, how far
does the return detour?

**What it is.** A read-only pass in the family of `--cut-report` and `escape` (`src/analysis/return_path.{hpp,cpp}`). It adds no copper and changes no
file. Off unless nets are selected:

```
tracemaker return-paths BOARD --nets 'DDR*,*CLK*' [--netclass NAMES] [--diff-pairs] [--reference-layer PATTERN=LAYER]
                              [--stitch-radius-mm 5] [--warn-detour-mm 2] [--warn-separation-mm 1] [--min-void-mm 0.1] [--sample-mm 0.05]
                              [--refill | --no-refill] [--json FILE] [--strict] [--view [--view-port N]]
tracemaker route BOARD -o OUT --return-paths 'DDR*' [--return-path-classes NAMES] [--return-path-pairs] [--return-path-radius-mm 5]
```

`route --return-paths` audits the board as routed, refilling the zones first (the fills in the file predate the new vias, which have antipads); the report
goes to the log and the `--json` summary (`return_paths`) and each net's path to the viewer. `--strict` exits 4 when any net has a warning (thresholds are
warnings, not DRC errors). Net selection: KiCad wildcards on net names, net classes, and the halves of differential pairs (`route::named_pairs`).

**Model.** A geometric model, not a field solver (no Palace; no impedance, skew or length matching).

1. *Reference copper.* The filled zones of each copper layer (antipads and zone holes are holes in the reference polygon; zones without fills are refilled with
   the engine's refill, doc 05 §36, and the report says so).
2. *Reference layer.* Of the layers adjacent to the signal layer, the one with the most copper under the net's traces (a power plane is a valid reference);
   `--reference-layer` forces it per net pattern.
3. *Over copper.* The trace is sampled every 0.05 mm; where copper is under it the return is its mirror image. A stretch without copper longer than `--min-void-mm`
   is a void; its ends are found to within a micrometre by bisection.
4. *Across a void.* The return is the shortest path from the void's entry to its exit that stays on the remaining reference copper: A* over the visibility graph
   of the region's vertices near the void (Lee and Preparata, 1984), the window growing until a path exists. The **detour** is that path minus the trace
   between the same two points (at least 0), the **separation** the farthest the path gets from the trace. If the copper does not connect the two ends (a split
   plane) there is no return path on that layer: the void is reported as a split.
5. *Layer changes.* At a signal via, the reference nets above and below are the nets of the copper around it (the via's own antipad is a void by design). If they
   are the same net the return closes through the nearest stitching via or through-hole pad of that net inside `--stitch-radius-mm`; if they differ, through the
   nearest capacitor that has a pad on each. Otherwise the change is counted as a missing stitch.
6. *Ends.* At a pad the assumed return pad is the nearest pad of the reference net, not one assumed ground ball (the comment on the issue).

**Report** (text, JSON, and the `return_path` viewer message, docs/13): per net the layers and their reference, length, `void_crossings`, `detour_mm`,
`max_separation_mm`, `splits`, `missing_stitches`, length with no reference layer, and per void, layer change and trace end the numbers behind them. Warnings:
detour or separation over the thresholds, a split, a missing stitch, a trace with no reference layer (no zone fill on either adjacent layer).

**Viewer.** An overlay (`viewer/src/returnpath_draw.ts`): the signal in cyan, the return in red shifted a few pixels so the two can be told
apart, with arrows (the return flows from the end of the trace back to its start), and for the selected net callouts for the signal pad, the assumed return pad,
the signal via, the return via or capacitor (or a missing stitch), and the separation. `P` toggles the overlay; the side panel lists the audited nets worst first and
a click zooms onto one. `return-paths --view` serves a board and its audit with no router running; `route --return-paths --view` shows it after the routing.

**Cost.** The reference copper of a layer is indexed (`src/analysis/region.hpp`): edges and vertices in a 1 mm grid, and 0.25 mm rows for the inside test, so a query
costs its neighbourhood and not the whole pour (the plane of a large board has hundreds of thousands of edges, mostly antipads). Every indexed query has a linear
reference (`island_of_linear`, `crosses_linear`, `nearest_boundary_distance_linear`, `vertices_near_linear`) and `tests/test_return_path.cpp` compares them on a pour with
antipads, a slot and an island (and on square antipads, where a pad at the centre is exactly as near to four edges: the first edge in the region's order wins in both, so
the answer does not depend on the order the grid is walked in). Measured on this machine (one core): the Jetson AGX Thor baseboard demo, 291 nets of `*CLK*,*DQ*,*USB*`, took 105 s before the index and
9 s after; the 12-layer vme-wren demo, 236 nets, 38 s including the refill of its 123 zones (it did not finish in 8 minutes before); RoyalBlue54L-Feather, 7 nets,
0.5 s (`bench/records/issue7/samples/timings.txt`). Most of what is left is the shortest paths across many small voids.

**Hooks left, not built.** A router cost for crossing a reference void, suggested stitch-via sites, and automatic rerouting: the issue's non-goals.

**Limits.** Arc tracks are not analysed (a warning says so). The detour of a trace that starts or ends over a void is measured from the nearest reference copper, not
from a modelled return pad. Return current also flows through the plane on both sides of the trace and through other layers; this is the shortest-path estimate on the
adjacent one. Where a trace starts or ends over a void (a pad at the centre of an antipad) the return regains copper at the nearest boundary point; when
several are exactly as near the first in the region's edge order is taken, and the detour of such an end can change by half a millimetre with that choice (1.6 mm
or 2.1 mm for one SWD net of the RoyalBlue demo), so a number near a threshold there is an estimate, not a verdict. Antipad polygons come from the fills as drawn (a 32-gon circle, not a true circle), a few micrometres in a 1 mm antipad. Results on the acceptance picture
of the issue (about 4.87 mm separation at a processor dogbone field, about 1.00 mm at the memory) were not reproduced: that board is not here.


## 43. Footprint check against datasheet land patterns (issue #5, 2026-10-14, D115)

**Problem.** A footprint can be DRC-clean and still not be the part's land pattern: a library footprint that is for the wrong package, a pad that was nudged
to make a route fit, pins numbered the wrong way, a drill that is too small for the lead. Routing such a board is wasted effort. The issue asks for an
option that checks components against their datasheet footprints and calls any discrepancy an error, with a trusted list of datasheet brands.

**What it is, and what it is not.** TraceMaker does not read datasheets: a land pattern in a PDF is a drawing, and extracting numbers from it is a job for a
person (or a model) whose result must itself be checked. The check works on **references**: records of a land pattern made from a datasheet, each saying where it
came from. A footprint is compared with the reference made for it, and only with a reference whose **brand is on the trusted list**; a reference from any other
source gives no verdict (the footprint is reported `untrusted`, never as fine). The check verifies a footprint against a record somebody vouched for, it does
not vouch for the record. Read-only; nothing is fetched from the network.

```
tracemaker footprint-check BOARD --refs DIR_OR_FILE [--trusted-brands FILE | --trust-all] [--only 'U*,J*'] [--require 'U*,J*']
                           [--mpn-field NAMES] [--position-tol-mm 0.05] [--size-tol-mm 0.05] [--drill-tol-mm 0.05]
                           [--all] [--json FILE] [--strict] [--view [--view-port N]]
tracemaker route BOARD -o OUT --footprint-refs DIR_OR_FILE [--footprint-trusted FILE | --footprint-trust-all] [--footprint-require 'U*']
                           [--footprint-tol-mm 0.05] [--footprint-warn-only]
```

`footprint-check` exits 4 when a footprint differs from its datasheet (with `--strict` also on a warning), 1 when the library cannot be read. `route
--footprint-refs` runs the same check **before the first track is routed**: a discrepancy is an error and stops the job (exit 1, nothing written) unless
`--footprint-warn-only`; the findings go to the log, the `--json` summary (`footprint_check`, only the footprints with something to say) and the viewer.

**References.** A directory of JSON files (read in path order) or one file; `docs/footprint_refs/example-synthetic.json` is a synthetic example of the format
(its brand does not exist). Each entry names the brand, the part, the datasheet it was made from (`document` is required: a record that cannot be traced to a
document is not a reference; revision, page, figure and URL are kept and shown in the report), which footprints it is for (`match`: `mpn`, `lib_id`, `value`,
`ref`, KiCad wildcards, every list given must be satisfied; part numbers and values ignore case) and the pads: inline (`number`, `type` smd, thru_hole or
np_thru_hole, `shape`, `at`, `size`, `angle`, `drill`; millimetres, KiCad's y-down footprint frame) or `"footprint": "file.kicad_mod"`, the manufacturer's own KiCad
footprint, read by the engine's board reader (paste and mask apertures are not land pattern and are dropped). A reference may carry its own `tolerance_mm`.
Unknown keys, a missing datasheet, a match that selects nothing and a through hole without a drill are refused: a misspelt tolerance that is silently the
default would be a wrong answer from a verification tool.

**Trusted brands.** `trusted_brands.txt` beside the references, or `--trusted-brands FILE`: one brand per line, `Canonical | alias | alias`, compared without case,
punctuation or corporate suffixes ("Texas Instruments Incorporated" = "TI" if listed so). No list means nothing is trusted and the report says what to do;
`--trust-all` uses every reference and the report says that too. `docs/footprint_refs/trusted_brands.txt` is a starting point to copy and edit, not something
the tool applies by itself: whose datasheets to believe is the user's decision.

**Finding the reference.** For each footprint with pads and a designator: the references whose `match` it satisfies, the most specific (most selector kinds) first,
then library order; the first whose brand is trusted is used, and when several matched a note says which. The manufacturer part number is read from the
footprint's properties named MPN, Manufacturer_Part_Number, Mfr Part Number and the like (`--mpn-field` adds names). A footprint with no reference is
`unverified` (counted, listed with `--all`); `--require 'U*'` makes that an error for those designators. A reference only from untrusted brands gives status
`untrusted` and a warning (an error where required).

**The comparison.** The datasheet pattern is laid over the footprint: the library's choice of origin and of orientation is not part of a land pattern, so the
alignment is a translation and a rotation by a multiple of 90 degrees, mirrored or not (8 candidates; the translation is the median of the offsets of the pads
that share a number, which one or two wrong pads cannot move; the candidate with the most pads paired, then the smallest worst deviation, wins; a pattern that fits
several ways because it is symmetric is taken the way that agrees with the footprint's side). A mirror is not free: a footprint on the front must match as drawn, one
on the back mirrored (that is what flipping does); a pattern that fits only the other way is the error `mirrored`, the pin numbers run the wrong way. Then every pad:

| kind | an error when |
|---|---|
| `pad_count`, `missing_pad`, `extra_pad` | the footprint has other pads than the datasheet (an unnumbered non-plated peg the datasheet does not show is a warning) |
| `position` | a pad is farther than the tolerance (default 0.05 mm) from where the pattern puts it, after alignment |
| `size` | width or height differ by more than the tolerance; a quarter turn of the pad swaps them; custom-shaped pads are not compared |
| `drill` | a hole where the datasheet has none or the reverse, or a drill off by more than the tolerance (oval drills compared by their two sides) |
| `pad_type` | SMD, plated through hole and non-plated hole differ |
| `orientation` | a pad is turned to an angle that is not a quarter turn from the datasheet's (its size cannot be compared) |
| `pattern` | no pad number of the footprint is in the datasheet pattern |

Pad shape (rect, roundrect, oval) is not compared, only its extent. With two pads a displacement shows on both by half (the pair's distance is what is wrong).

**Report** (text, JSON, the `footprint_check` viewer message of docs/13): per footprint its status (`ok`, `mismatch`, `unverified`, `untrusted`), the datasheet it was
compared with (brand, part, document, revision, page), the alignment found, and each issue with its pad, a sentence, a few words for the board and where it is.
**Viewer:** a **Footprint check** panel lists the footprints with findings (errors first) and a click selects one, zooms onto it and lists its messages; rings on the
footprints that differ (red) or have an untrusted reference (amber), marks and short labels on the wrong pads of the selected one; `D` toggles it.

**Checked on real boards** (`bench/records/issue5/real-boards/`). These runs test the alignment, the rotation and the flip, not the datasheets: the references
are derived from the boards themselves. (1) On nine KiCad demo boards, a reference taken from the first front instance of every library footprint was compared
with every instance on the board: 3,144 footprints, front and back, at every rotation they had, all `ok` (the back ones aligned mirrored), none called out. (An
earlier version of the script derived references from back instances and read oval drills as round; the check rightly reported 'mirrored' and drill errors there, which is
what those references said.) (2) On video, CM5_MINIMA_3, vme-wren and the Jetson baseboard, the library footprints that appear on both sides: 2,257 footprints,
all `ok`. (3) A negative control: the same references with one pad moved by 0.2 mm and another widened by 0.3 mm were called out on all 32 footprints they applied
to on CM5_MINIMA_3 (61 position and 3 size errors). The check takes about a second on the largest of these boards (1,500 footprints).

**Limits.** The references are as good as whoever made them: a typo in a record is a typo in the verdict, and a reference from a trusted brand is only trusted
because the list says so. Only copper pads and non-plated holes are compared (not courtyard, silkscreen, paste or mask, not 3D models, not the pin functions
of the symbol). Pads of arbitrary angle are not compared by size. Footprints are matched by part number, library id, value or designator, not by reading the
datasheet link in a footprint's properties. Nobody has used the check on a board of their own against references made from real datasheets, and no list of
references ships with the tool: the example is synthetic.

## 44. Critical nets: JLCPCB's three routing rules (issue #24, 2026-10-14, D117)

**Problem.** JLCPCB's advice on routing is three rules: *route the critical signals first, keep vias few, keep a solid reference plane and never cross a split*. TraceMaker had the pieces
(`--first-nets`, `--via-cost-mm` and the via clean-up, `return-paths` after the route in §42, the component rules' roles in doc 15) but nothing joined them: the user had to name the
critical nets, vias cost the same for every net, and the router neither avoided nor reported a track over a plane void. This adds the three rules as options, off by default.

```
tracemaker route BOARD -o OUT --si-rules                       # the three rules together, with the settings below
tracemaker route BOARD -o OUT [--critical-auto] [--critical-nets 'CLK*,USB_D*'] [--critical-first]
                              [--critical-via-cost 3] [--critical-via-max 2]
                              [--split-cost 4 | --split-hard]
```

**Which nets are critical.** `--critical-nets` names them (KiCad wildcards, tier 1). `--critical-auto` adds the nets that the component rules' roles make critical (doc 15; the table is
`crules::critical_roles()`, every row a role that carries an impedance, differential-pair, length-match or via-limit rule in the catalogue) and the halves of differential pairs
(`named_pairs`, tier 2):

| tier | what | roles |
|---|---|---|
| 1 | clocks, crystals, RF lines: the signals that radiate and that nothing may disturb | crystal xin/xout, oscillator out, rf_line line, and the clocks of PCIe (refclk), MIPI, DDR3/DDR4 (ck), SDRAM, QSPI, SD/SDIO |
| 2 | high-speed differential links | USB 2.0 dp/dm, USB 3 sstx/ssrx, Ethernet mdi_pairs and line_pairs, HDMI/DP tmds, LVDS pairs, MIPI data, PCIe tx/rx, SATA pairs, and named pairs |
| 3 | memory and other fast parallel buses | DDR byte lanes and address/command, SDRAM data and address, QSPI data, SD/SDIO bus, Ethernet MAC bus |

The detection runs on the board whatever `--component-rules` says (it reads, it does not apply rules; a `--rules-override` file is honoured). The user's `--critical-nets` are tier 1, like clocks, and win over a role; the log names the nets per tier.

**1. Order (`--critical-first`).** Critical connections are routed before all others, tier by tier, shortest first within a tier, after `--first-nets` (which stay in front), and again
after every restart. Unlike `--first-nets` this is an order only: other nets may still rip a critical net during negotiation.

**2. Vias (`--critical-via-cost F`, `--critical-via-max N`).** A via costs a critical net F times as much as `--via-cost-mm` in every search, the clean-up stages included (their own
multiplier compounds), so it takes a longer way on one layer where there is one. `--critical-via-max` is a report threshold: a critical net with more vias than N is listed with a
warning. The vias of each critical net are counted in the report whether or not the option is given.

**3. Plane splits (`--split-cost P`, `--split-hard`).** `route/ref_map.hpp` answers, for every cell of the router's lattice on a layer that has a plane next to it, whether the cell's
centre is over the plane's copper. The reference of a layer is the adjacent layer whose zone fills cover at least 30 % of the board's bounding box (the larger if both; the fills in the file,
refilled by the engine where there are none); a plane layer with no plane beside it (the outer plane of a two-layer board) counts its own gaps, so a net cannot hop onto the plane to cross its
slot on the cheap. The fill is rasterised by scanline; `tests/test_critical.cpp` compares it with a point-in-region scan of the same region, cell by cell. A critical net pays P pitches
per lattice step (`--split-cost`) over a void, or may not enter one (`--split-hard`: a net with no way round a split stays unrouted, and the report lists it as not routed). It is a cost in the search, not a
change to the exact check of a commit. Cells within a critical net's own pad's radius plus 1 mm are never counted (the plane's antipad round a through-hole pad would otherwise close the pad in under `--split-hard`).
Three things make it effective: the smoothing pass (`smooth_paths`) may not shortcut a critical net over more void than the path it replaces; a critical net whose first path ran over a void, or hopped layers where a dearer
via was asked for, is searched again in a 20 mm window (`refine_critical`; A* is optimal in its window, which contains the first, and the first path is committed as it was if the refined one fails the exact check); and
a net with no void on its first path costs nothing extra. Connections that fail never get the wider search: a window that size on a connection that cannot be routed would spend the work budget.

**Report.** After the route, for the critical nets: the log (`critical nets after the route: N nets, V vias, C plane void crossings` and one line per warning), the `--json` summary
(`critical_nets`: options, per net tier, why, vias and length added, and where the board has a plane the voids it runs over, the detour and the splits from the audit of §42 on the refilled
board), a `critical_nets` event and each net's `return_path` event for the viewer (doc 09, doc 13). Warnings: a split crossed (no return path on that layer), a void run over, more vias than
`--critical-via-max`. The tiers and the options are on the `tui` screen with their help text like every `route` option.

**Off by default.** Without these options the route is the run it was: `tests/test_critical.cpp` and `bench/records/issue24/` show byte-identical boards on the `quick`, `planes` and
`planes --soft-zones` tiers. `--critical-nets` alone, with no cost or order, is a report only and also changes nothing about the copper.

**Measured** (`bench/records/issue24/`). Planes tier with `--soft-zones`, 4 boards with 28 critical nets (by role or pair), 3M work units, one seed; the baseline is `--critical-auto` alone (the audit on the unchanged copper). Compared on the nets
that both runs routed, so that a net one run could not route does not count as having no crossings:

| options | critical nets routed | connections routed (of 882) | common nets | vias | void crossings | splits |
|---|---|---|---|---|---|---|
| baseline | 25 / 28 | 807 | | | | |
| `--critical-first` | 26 | 806 | 23 | 18 -> 20 | 62 -> 72 | 22 -> 23 |
| `--split-cost 4` | 21 | 805 | 21 | 18 -> 16 | 57 -> 52 | 20 -> 11 |
| `--critical-via-cost 3` | 21 | 805 | 21 | 18 -> 12 | 57 -> 47 | 20 -> 11 |
| `--split-cost 4 --critical-via-cost 3` | 21 | 805 | 21 | 18 -> 14 | 57 -> 48 | 20 -> 11 |
| `--critical-first --split-cost 4` | 25 | 801 | 22 | 17 -> 17 | 63 -> 68 | 21 -> 18 |
| `--si-rules` (all three) | 27 | 799 | 24 | 19 -> 15 | 70 -> 68 | 26 -> 25 |

Read as: the split cost and the via cost, without the order, roughly halve the splits crossed (20 -> 11) and cut vias; `--critical-first` by itself adds crossings, and with it the benefit of the split cost mostly goes (21 -> 18 with the split cost,
26 -> 25 with all three), so `--si-rules`, which is all three as the issue lists them, is not the best measured combination: `--critical-auto --split-cost 4 --critical-via-cost 3` is. Variation between runs is as large as some of these
differences: the critical nets that two of the runs fail to route (four USB pairs on StickHub) are also unrouted in a single-variant run of the baseline, so which portfolio variant wins moves the routed counts by a few nets and a few
connections, and the clean-pass count (2 of 8) did not move at all. Without `--soft-zones` (plane fills block routing) the baseline routes 3 of the 28 critical nets and `--si-rules` 4, with the same 396 of 879 connections. Crossings count voids
under the net including via antipads. A first version that searched a 20 mm window from the start made `--si-rules` route 3 of 147 on RoyalBlue (failing critical connections spent the work budget); the wider window is now searched
only after a critical net's first path crossed a void or hopped layers. With all options off the quick, mid, planes and planes `--soft-zones` tiers are byte-identical to `main`.

**Five seeds (doc 18 A5, 2026-10-28, D146; `bench/records/m21-a5`).** The same comparison was repeated over seeds 1-5 on a later
binary (C5's crowded-source portfolio). No critical-net measure varies with the seed: the differences between the options are
systematic. On the nets both runs route:

- `--critical-via-cost 3` cuts their vias by 4 and crossings by 3.
- `--split-cost 4` cuts crossings by 6 and adds 2 vias.
- Both together cut vias by 2 and crossings by 4.

The one-seed table's 20 -> 11 splits did not recur. `--critical-first` routes 27 of the 28 critical nets against 23 to 25 without it
(RoyalBlue's crystal net and debugger USB pair are routed only with it). It costs 6 connections of the other nets in every seed, and
with it the cost terms change nothing on the common nets. `--si-rules` keeps all three: its purpose is the critical nets, and the
costs alone are still available.

**Limits.** The tweet the issue quotes gives no numbers, and none were copied: 3 for the via multiplier and 4 pitches per step for the split cost are the values of `--si-rules`, chosen on the
benchmark runs recorded, not derived. The cost map knows the zone fills of the file, not the antipads of vias the route adds (the audit after the route does, on a refilled board). Only the
smoothing pass is made split-aware; the other post-passes (length tuning, pair coupling) are not. A rule's own `plane_net` parameter (doc 15 USB2-09, ETH-13) is not read: the reference of a layer
is the adjacent layer with most copper. A plane that covers under 30 % of the board is not a reference plane. Net classes, via budgets per role and a hard cap on vias were not built (the
report threshold is the cap).

## 45. Rule relaxation spends nothing on power nets (`--no-neck-nets`, 2026-10-17, D124)

When a board only routes under looser rules (reports/realworld, the rule-escalation ladder), the relaxation goes to signals. Power and ground nets have the least margin (current, drop), so they keep the
board's own values. Two parts: (1) the **rule file** of a relaxed stage keeps each power net in a copy of its class (`<class>_keep`) with the board's own clearance and via sizes while the other nets take
the tier's values (`reports/realworld/py/rules.py: apply(..., keep=power_nets(text))`: names such as `+3V3`, `5V`, `VBAT`, `GND`, and every net of a class the designer made 0.4 mm wide or more); (2) the router
option **`--no-neck-nets A,B,...`** (`RouterOptions::no_neck_nets`) takes those nets out of the escalation ladder's **neck-down** (the narrower track and the small via the router falls back to when a pad is boxed in): they keep
their class width and class via or stay unrouted. Empty by default: no other behaviour changes. Test: `tests/test_stall.cpp` "no_neck_nets" (a 0.35 mm gap routes only by necking down to 0.15 mm; listed, the net does not route).
A relaxed routing is also **simulated** before it counts: `reports/realworld/py/safety.py` (crosstalk of every compromised signal pair, IPC-2221 and ngspice DC drop of every narrowed net, via impedance; verdict PASS/WARN/FAIL).

## 46. Shove with bending: legalisation that can cut a track (`--legalize-subdivide`, 2026-10-17, D125)

**Problem.** `legalize_routes` (§41.3) moves the vertices a route has. A long straight track has two, both often on pads, so it can only move as a whole or not at all: where an existing neighbour sits too close to its
middle, nothing can give, although a kink would. (The case raised by the owner: a via jump needs room that a nearby track could free by bending.)

**What was built.** `LegalizeOptions::subdivide_mm` (router option `--legalize-subdivide MM`, off by default; with `--legalize` or `--relax`). Every unlocked route track is cut into pieces of at most that length
before the sweeps, at the vertices of same-net copper that lie on it (a junction or via stays a vertex, so the copper stays joined whichever way the pieces bend) and evenly in between. The projection moves
only vertices that are in a violated pair, so the track bends only where it is pinched. After the sweeps a vertex that is within 0.5 um of the line through its kept neighbours (and is not a junction) is merged away, so a
track that did not need to bend comes back as the one segment it was. Locked tracks and foreign copper are untouched; every route that is kept still passes the exact check. Test (`tests/test_txn.cpp`, `[legalize]`): a straight
10 mm track between two fixed pads with a locked neighbour 0.06 mm from its middle (rule 0.1 mm) cannot be resolved without cutting, resolves with a 1 mm cut (it bends, the pieces that stayed straight merge, the DRC is clean, ends and
chain intact, same result twice).

**In the closure loop** (`reports/realworld/py/closure.py`, the real-world study): after a relaxation lets nets through, the *shove* step puts the nets that just took a tier back one tier and runs the router with
`--legalize --legalize-subdivide 0.5` on the copper of that round (violations the relaxation left are pushed apart where room exists); the result is kept if it removes violations and no connection opens (a connection that opens
has to be paid for by ten violations removed). It runs again after every further relaxation. Measured on the stuck boards before it was made selective (DronPi, closure-2): putting *every* relaxed net back at once gave
8 open (was 1) and 518 DRC violations (was 728), and routing again under `--relax` gave 4-5 open (E3: 29, was 3), so neither is used.

## 47. Escape features from the EtherCAT shield review (2026-10-17, D126)

`reports/realworld/ethercat_qfn_analysis.md` (a review of the EtherCAT shield, a LAN9252 in a QFN-64 at 0.5 mm pitch that no run closed) suggested five changes in order of expected payoff. Four are built, each **off by default** (no routed
board changes without them), each with a test in `tests/test_stall.cpp` (`[escape]`):

| Option | Review item | What it does |
|---|---|---|
| `--escape-length MM` | 1 (bundles) and 3 (length) | Perimeter corridors of the escape plan run MM past the package edge (2 mm by default), one lattice step at a time, as long as a track of the net fits against the fixed copper: parallel straight escapes of the pins of one side, which keep their order, as the designer draws them. `RouteResult::escape_corridor_mm` is the reserved length. |
| `--escape-persist` | 3 (persistence) | A ripped-up connection gets its pins' corridors back (`pad_plan` keeps the planned cells; `unrelease_escapes` in `rip`), and a pin's corridor is not released while another connection of its net with a pin on the same package is open. `escape_reclaimed` counts the returns. |
| `--radial-supply`, `--radial-penalty MM` | 2 (radial supply pins) | In the spanning tree an edge between two pins of one dense package costs MM (10 by default) more for a net with 3+ pins there (exposed pads exempt): each pin goes to a capacitor or via beyond the package. `package_pin_edges` counts the pin-to-pin edges of the plan. |
| `--via-drops` | 4 (off-lattice via sites) | A pin of a dense package may drop to a via off the lattice, up to about 1.5 mm (20 lattice pitches) out in one of 8 directions, between the neighbours' tracks, then go on on another layer (endpoint cost = both legs plus a via); `commit` writes the track, the via and the track. |
| `--escape-stubs` | 1 (bundles), the exact part | With the escape plan: a pin offers the end of its straight corridor (`--escape-length`) as a start point, reached by one exact off-lattice segment at a quarter of its length: parallel escapes at the pad pitch, which the lattice cannot draw. EtherCAT: stubs of 3 mm or more on 13 pins instead of 1 (183 of 207 routed, no better than the corridors alone). |

Not built: review item 1's planar-order bundle router proper (the long straight corridors and stubs are its first-order effect; `--buses` lanes on the EtherCAT GPIO group and on the fpga-dongle's I/O banks made it worse, 177 -> 177/181 and 307 -> 262), and item 5 (a back-layer tunnel under the QFN for same-net supply pins). In the closure loop the escape plan is a *trial* round (kept only if KiCad then shows fewer open connections): EtherCAT 28 -> 21 open at 40 M work.

**Measured** (router's own count at the board's rules, 20 M work, first closure round, `--escape-plan` plus the option): EtherCAT 177 of 207 routed (base) -> 184 with length 12, 185 with length 12 and drops, persistence and radial supply alone or together 179-182; the other seven boards
see no change or a few connections either way (E3 242 -> 237 with length 12). See `bench/records/escape-features/`.

## 48. Net-less mask openings and the fine-lattice finish (2026-10-17, D127)

Two causes of "fixed copper encloses the pin", found on the real-world boards (reports/realworld, py/closure.py):

1. **Mask graphics.** A footprint that draws a solder-mask opening over the pads of two or more nets (a solder jumper, a microphone's pad group) makes a net-less opening, and the router keeps every track and via 0.1 mm away from it (the
   solder-mask rule of the DAC 2020 boards). A pin inside cannot start. `--soft-mask-graphics` (`Obstacles::set_soft_mask_graphics`, off by default) takes those openings off the router's keep-outs; KiCad's mask checks then flag
   what lies in them (judgement class in the ledger). kitspace_test-jig: its solder-jumper net `Net-(JP3-Pad1)` routes 0/2 -> 2/2 connections. Test `[mask]` (a pin inside a drawn opening routes only with the option).
2. **Narrow channels.** Pad 2 of memsarray's microphone (DVDD) has 0.35-0.4 mm gaps to the pads around it, and the only way out is a diagonal between two ground pads. It routes at a lattice pitch of 10 um and not at 15, and only when the net
   and its neighbours (a gap is judged with the larger clearance of the two nets) are at the loosest tier. The closure loop's *fine finish* does this for each open net in turn, on the copper of the best state: `--only-net NET --pitch-um 10..20` (10 um up to
   60 x 60 mm, 14 um up to 100 x 100 mm, 20 um beyond), kept only if KiCad then shows fewer open connections. memsarray: 1 -> 0 open. No router change: the option existed.
3. **Copper graphics.** Net-less copper drawn as *board* graphics (polygons on a copper layer: Hardware_Playground E3, an EasyEDA import, has nine of them; three boards of 1,164 in PCBench have any) is fixed copper that no track may touch,
   and the pins inside it are enclosed (E3: the two `+VB` pads of the MP1584 module U7 and of U6, "boxed in" in every run; reproduced on a board with nothing but U7, `reports/realworld/repro/`). The polygons are the designer's manual pours.
   `--soft-copper-graphics` (`Board::infer_graphic_nets`; `drc::build_copper`, `Obstacles`) gives each one the net of the pads, tracks and vias it touches when that is exactly one net (several nets or none: it stays net-less and blocks as before):
   that net may touch it and has its pins in it connected through it, no other net may. **First version, wrong:** ignoring the polygons altogether closed E3 (0 open) with 68 added `shorting_items` (tracks of different nets touching one polygon),
   which is a short, not a compromise; the ledger now counts `shorting_items` as a failure of acceptance. E3 `+VB` alone: 20 of 31 -> 22 of 22 connections (nine are satisfied by the pour). Test `[mask]` (a pin inside a polygon on both copper layers routes only with the option).

## 49. Ordered first nets (2026-10-18, D128)

`--first-nets` moved the listed nets to the front as a group (a stable partition); within the group the router's own order (shortest first) applied, whatever the order of the list. `--first-nets-ordered` (off by default) routes them in the order of the list, in all three places the front group is built (connection list, bundle order, restart order). Use: the pins of a dense package listed round its perimeter, so that no escape has to cross its neighbour's.
Found while testing the EtherCAT shield: a "ring order" and an "open nets first" reroute of the same 13-52 nets gave identical results, because the order was ignored. Test `[critical]` (two crossing nets: the first of the list gets the crossing only with the option).
Result on the shield (study tool, `reports/realworld/py/closure.py` package reroute): ripping the 13-52 nets of the pins round the open ones and routing them together, in pin order and with the escape plan, ended at 9-15 open against 3 before; routing them one at a time (`--only-net`) in 12 orders ended at 4-15 open. The router does not rebuild a comb from scratch; the group reroute is kept in the study tools as a trial that is accepted only when KiCad shows fewer open connections.

## 50. Bundle (river) escapes (2026-10-18, D129)

**Before.** The router routes one connection at a time, each along its own cheapest path. The sixteen to thirty pins that leave one side of a QFN for one connector therefore take diagonal shortcuts that cut across their neighbours' channels, and the pins behind them are "boxed in": on the EtherCAT shield (LAN9252, QFN-64, 0.5 mm pitch) no run closed fewer than 3 connections, and the designer's own routing, a straight 0.5 mm-pitch comb of 5-19 mm that peels off at the pads of a header 40 mm away, was out of the router's reach: group rerouting in any order (§49) ended at 4-15 open, escape corridors only reserve ground (the net still bends early), and `--buses` lanes follow a leader that has already bent (§38). Review item 1 of `reports/realworld/ethercat_qfn_analysis.md`.

**What it is** (`--bundle-escape`, off by default: without it nothing changes; `--bundle-min N`, default 3; `route/bundle.{hpp,cpp}`, called from `Router::route_bundle_escapes` after the escape plan and the coupled pairs, again after every restart). Not a search per connection:

| Step | What |
|---|---|
| Groups | Unrouted two-pad connections with one pad on the perimeter of a dense package (≥ 8 copper pads, pitch ≤ 1.3 mm, SMD, within 3/4 pitch of one side of the pad-centre box; corner pins and thermal pads are not perimeter pins, as in the escape plan) and the other pad on another part, keyed by (package, side it leaves from, other part, **side of that part its pad is nearest to** (ties: the side facing the package); a header's two columns arrive from their own sides). Fewer than `--bundle-min` connections: left to the router. Larger groups first. |
| Spine | One A* for a track as wide as the whole block (lane span + a track width) on an octilinear grid (0.5 mm), from just outside the pad row (the block's round cap clears the pins by one clearance) to the neighbourhood of the front of the destination side. Turns are 45° and at least `2·half-span·tan 22.5° + 2 steps` apart so that the inner lanes of a turn keep a positive length; each edge is the router's exact segment check (`Obstacles::segment_state`, strict) of the wide track, memoised. Cost: length + 6 steps per turn; at most 3 M expansions (geometry, not charged to `--work`, like the pair legs' set-up). |
| Planarity | Lanes peel toward their pads, so the lane nearest the pads' side must have the pad that comes first along the lanes' last direction. Pins and pads come in whatever order the netlist gave them; the longest run of lanes that agree (strictly, 0.3 mm apart) is the bundle, the others are left to the router. Fewer than `--bundle-min` agreeing: no bundle. |
| Lanes | Lane k is the spine offset by its pin's distance from the middle of the block (rigid offsets, mitred at the corners: the order of the pins is the order of the lanes, so lanes cannot cross), prefixed by the straight run from the pad. It is walked in 0.25 mm pieces while each passes the exact check; the lane peels off at the **last** place from which a leg to its pad passes: a diagonal then a straight run, or a straight run then a diagonal, no turn over 45° (so lanes hug the block and leave one by one, as in the designer's comb), but never behind the pad. A lane with no such place is left to the router. |
| Placing | `place_bundle_lane` checks every piece again with the exact test and adds the tracks as the connection's copper: routed, `bus_lane` (clean-up leaves it alone) and `bundle_lane`: no other connection may rip it (`commit`: "would rip a bundle lane"). A restart rips everything and the bundles are placed again. |

Everything is checked by the router's own exact test before it is committed (rule 1), the order of groups, lanes and searches is fixed (rule 2), a connection without a lane is routed as before, and a lane is a transaction in the sense that a refused lane changes nothing.

**Result.** Router's own count on the EtherCAT shield at the board's rules, 20 M work, `--soft-zones`: base 177/207 routed; escape features alone 179; `--bundle-escape` 185; with `--escape-plan --escape-length 12` **189** (30 unrouted -> 18). Eight lanes are placed: five to the right column and three to the left column of P1, straight 0.5 mm-pitch runs for 10-15 mm (render `reports/realworld/tmp_img/ec/b_Ba.png`). With the designer's own copper as seed the same board stopped at 163-182 (§47 table): the comb alone is not enough; what is left is the top side (the Ethernet pairs and their passives, short connections no bundle covers), the supply pins, and lanes that are not planar on one layer (the designer puts those on the back layer with vias). Tests `[bundle]` (`tests/test_stall.cpp`): the pins of one side leave as straight parallel lanes, deterministic and DRC-clean; a pair of crossed pads loses lanes; off by default.

**Not built.** A second layer for the lanes that are not planar (pin-to-via drops at 0.5 mm pitch need two staggered rows), merging the lanes of two sides that go to one destination side, bundles to passives (short) and to parts beside the package, a spine that bends round placed bundles' future neighbours.

## 51. Supply first (2026-10-18, D130)

**Before.** After the bundle escape (§50) the last open connections of the EtherCAT shield were all on the core-supply net (`Net-(C12-Pad1)`: U1 pins 6, 24 and 38, tied under the package on the back layer by the designer) and on `+3V3` (seven pins on all four sides, each going radially to a via): nets with several pins on one package, which the router routes late, as spanning-tree edges between pins 1-3 mm apart, round the package and across the pins' escape band.

**What it is** (`--supply-first`, off by default). Every net with two or more perimeter pins (§50's definition) on one dense package and no pour (no zone of the net) is added to the `--first-nets` set: routed before everything else and not ripped by anything that is not first itself (`commit`: "would rip a --first-nets connection"). The bundles of `--bundle-escape` are still placed before it. Placing them after the supply nets (so that the comb would leave the supply pins' via sites free) was tried and was worse: 20 against 13 unrouted on the shield.
Nothing else changes: the order within the group is the router's own. On the shield it picks `+3V3`, `Net-(C12-Pad1)` and `Net-(C16-Pad1)`.

**Result** (router's own count, 20 M work, `--soft-zones --escape-plan --escape-length 12`): bundles alone 18 unrouted, with `--bundle-min 1` 14; `--supply-first --bundle-min 1` **13** (194 of 207). `--bundle-min 1` makes every package connection a lane of its own (a block one track wide: the spine search is then an ordinary 45-degree search before the others); alone it gained 4 connections on the shield. Test `[bundle]` (supply nets first: legal, deterministic).

**Study tools** (`reports/realworld/py/closure.py`, `combine.py`): `--round0 "ARGS"` adds router arguments to the first from-scratch route only; `bundle_reroute` (a finishing step: every signal net of the package round an open pin is ripped up and the package's connections are placed again as bundles, in four option sets and three seeds); `--region-crossover` (the combine step also takes the nets of a donor state within 3, 6 or 10 mm of the open end points together, `combine.nets_near`).

## 52. Package tunnels (2026-10-18, D131)

**Before.** The designer ties the core rail of the EtherCAT shield (`Net-(C12-Pad1)`: U1 pins 6, 24 and 38, on three sides) under the package on the back layer, with a via a millimetre out of each pin (review item 5, `ethercat_qfn_analysis.md`). The router connects such pins as spanning-tree edges round the package on both layers. In the best states of this study (§50) the only open connection was always this net: pin 38 and its capacitor, cut off from the trunk by the ground vias of the thermal pad and the tracks of the neighbouring pins.

**What it is** (`--package-tunnels`, off by default; `route_tunnels` in `route/bundle.cpp`, run before the bundles in `Router::route_bundle_escapes`, also on a warm start for the connections still open). For every unrouted connection whose two pads are perimeter pins of one dense package on the same copper layer, at least 2 mm apart: a stub straight out of each pin to the nearest place (0.1 mm steps, up to 1.8 mm past the pad edge) where the stub and a via of the net pass the router's exact checks; then the run on the other outer layer between the two vias, one A* (octilinear, 0.25 mm grid, exact checks per step, the spine search of §50 with a track as wide as the net) and a last piece to the via. Nothing is placed unless the whole tunnel passes; it becomes the connection's copper, routed and protected from ripping like a lane. Tunnels go **before** the lanes: after them no via fits between the pins' lanes at the board's rules (tried: no via site for any of the three tunnels on the shield).

**Result.** Without lanes all three tunnels of the shield are placed (`+3V3` 14-7 and 20-14, the core rail 24-38). In the router's own count at the first-round rules (T0 vias of 0.6 mm) they cost connections (190 against 194 of 207 with lanes and supply first); the closure loop, which works at its relaxed tiers (0.4 mm vias), is the test: see `bench/records/closure/README.md`. Test `[bundle]` (a net between two opposite pins of the package: two vias, tracks on both layers, DRC-clean, deterministic).

## 53. Generated pours and the layer-count advisor (2026-10-27, D138)

M20's C3 (doc 18 §4). PCBench boards have no zones; §18 measured what leaving the poured nets to a pour could give
(4 of 34 boards complete when those nets are skipped) and called creating pours a possible feature. This section builds
it, with a way to change the copper layer count and an advisor that tries several counts.

**Pours** (`route --pour auto|NET@LAYER`, repeatable; `passes::plan_pours`, `BoardEditor::add_zone`). `auto` adds one
pour, only to a board without copper zones: the ground net by name (`crules::ground_like_name`; the one with the most
pads) on In1.Cu when the board has inner layers, else on B.Cu. `NET@LAYER` adds that net on that layer. The zone is the
outline's box plus 0.5 mm (the fill stops at the board edge), clearance the net class clearance but at least 0.3 mm,
minimum width 0.25 mm, islands removed, and **solid pad connections** (below). A pour turns on soft zones (§36): it is
filled before routing so the router sees the plane, other nets route through it, and the refill, the refill repair and
the thermal check after routing decide what it connects. The output holds the zone with the engine's last fill; the
summary lists each pour (`pours`: net, layer, reason, clearance, polygons, filled area).

**Layer count** (`route --copper-layers N`; `tracemaker layers BOARD --count N -o OUT`;
`BoardEditor::set_copper_layer_count`). Inner layers are added after the last inner entry of the layer table, in the
file's own numbering (KiCad 9's even ordinals, In1 = 4, or the older In1 = 1, told apart by B.Cu's ordinal) and quoting;
through-hole pads take the new layers through their `*.Cu`. Layers are removed from the top inner one down, and only if
nothing names them (tracks, arcs, blind or micro vias, zones, graphics, texts, pads); otherwise the edit is refused and
the file is untouched. A stackup block is removed so KiCad builds its default one for the new count. Untouched content
stays byte for byte; 2 → 4 → 2 gives the input back (test `[layers]`).

**Advisor** (`route --try-layers 2,4,6`; `app::run_layer_advisor`). Each count is routed in turn, fewest first, with the
same options; a count the board cannot take (inner layers in use) is recorded as not tried. It stops at the first count
the engine judges complete (every connection routed and, with zones, nothing unconnected after the refill) and writes
that board; if none completes it writes the count with the fewest open connections (ties to fewer layers). The summary's
`layers` holds the chosen count, whether it completed, and per count the routed and open connections, vias and seconds.

**Thermal reliefs or solid.** The first run gave the pour KiCad's default, thermal reliefs. On the 33 non-clean
PCBench boards of tiers B to D (`pcbench-bd-fail`, 10 M work, no GPU, KiCad judging with zones refilled) 22 boards gained
`starved_thermal` errors, 2 to 18 each: routed tracks of other nets cut the spokes off the pour. The thermal repair of
D137 rerouted one pad at a time with the first pass's whole budget, which took Aleste from 28 s to 3,708 s (3,400 s of it
in that repair) and still left 12. Solid connections only need the fill to touch the pad: the second run has no starved
reliefs and no other added errors except two `solder_mask_bridge` on the Teensy test layout (routed B.Cu tracks of
other nets across a net-less B.Mask circle that now exposes pour copper; §48's mask openings are not yet kept out of a
generated pour).

**Pours on the 33 boards** (`bench/records/m20-c3/`; KiCad's count after its refill):

| Run | Clean boards | Open after refill (sum) | Better / worse than without | Wall time (3 jobs) |
|---|--:|--:|---|--:|
| Without a pour (`c3-bd-base`) | 0 | 1,368 | | 1,267 s |
| `--pour auto`, thermal reliefs (`c3-bd-pour`) | 0 | 1,297 | 20 / 8, 22 boards with starved reliefs | 11,240 s |
| `--pour auto`, solid (`c3-bd-pour2`) | 0 | 1,290 | 18 / 10 | 3,905 s |

The pour takes the ground net off the track router (serial_gw routes 78 connections instead of 172), but on two layers
the back-layer plane is cut into pieces by the signal tracks that share it, so what the pour joins is not all of the
ground net: the refill repair then has to route the pieces together through fixed fills. Large drops are on MonApollo
(96 → 55), poncho_fpga (80 → 55), dorkyboard (20 → 13) and Aleste (363 → 341); E3 (13 → 22), Teensy (30 → 48) and
LFK78 (45 → 51) are worse. No board completes, with or without the pour: on these boards the open connections are the
fan-outs of §18 that do not fit under the default rules, and a pour does not move them. §18's what-if, which treated
the poured nets as connected for free, is the upper bound this does not reach on two layers. The pour run is about three
times slower: the soft-zone first pass checks the fills, and the refill repair routes against them as fixed copper.

**The advisor against a brute force** (`bench/layer_advisor_check.py`). The 14 two-layer boards of tiers B and C in
`pcbench-bd-fail` are converted to 2, 4 and 6 layers (`tracemaker layers`), each copy routed and judged by KiCad with
zones refilled; the brute force's answer is the fewest count KiCad calls clean. The advisor, on the original board,
gives the same answer on all 14: MicroMaple completes at 4 layers (its written board is byte-identical to the brute
force's 4-layer board), the other 13 complete at none of 2, 4 or 6, at this budget and the default rules. With
`--pour auto` on both sides (the pour goes on In1.Cu once there are inner layers) the answers match on all 14 again:
serial_gw completes at 4 layers with the ground plane and at none without it; MicroMaple needs 6 with the plane and 4
without it.

| 14 boards, KiCad's count | 2 layers | 4 layers | 6 layers |
|---|--:|--:|--:|
| Clean without a pour (`c3-layers`) | 0 | 1 | 1 |
| Open after refill without a pour | 293 | 296 | 329 |
| Clean with `--pour auto` (`c3-layers-pour`) | 0 | 1 | 2 |
| Open after refill with `--pour auto` | 262 | 286 | 322 |

No run added a routing error. More layers did not lower the open count at the same budget; why is not established (the
open connections are mostly fan-outs of fine-pitch parts on the outer layers, which inner layers reach only through a
via in the fan-out). Advisor and brute force agree on 28 of 28 answers, so the gate's second half is met; the first
half, boards completed with a pour against without, is 0 against 0 on the 33 boards at their own layer counts and 1 against 1
(4 layers) and 2 against 1 (6 layers) on the 14. Tests `[pour]`, `[layers]`.

## 54. Unfilled zones as planes, and custom hole clearance in the router (2026-10-27, D140)

Found on a 1,194-connection, four-layer WholeBoard board (an eight-port PoE switch: every part on F.Cu, GND zone on In1.Cu,
+54V zone on In2.Cu, both written without a fill, JLCPCB rules).

**Unfilled zones.** A zone with no `filled_polygon` gave the router nothing: it neither saw the plane as a target nor kept
other nets off it. The plane nets were joined pad to pad by tracks (1,359 mm of GND and 414 mm of +54V on the routed board,
some of it on the other net's plane layer), and those 0.8 mm power tracks crowded the escapes of the 0.5 mm-pitch QFN-56
controllers where the last open connections were. Now (`RouteJob::fill_planes`, on by default; `route --no-fill-planes`
turns it off) every copper zone without a fill is filled in memory before routing, as KiCad will fill it, and the run uses
soft zones (§36): a plane net's pads drop a via into their plane (plane targets), other nets route through, and the zones
are refilled after routing to judge connectivity. The output keeps the zones as they were written; KiCad fills them. Test
`[pour]` ("a zone without a fill is filled for routing").

**Custom hole clearance.** The router kept only the board minimum hole clearance (0.2 mm here); custom `hole_clearance` rules
were checked by the DRC but not by the router. JLCPCB's "Hole to copper" (0.254 mm, no condition) was then broken wherever a
0.5 mm neck-down via (0.1 mm annular) sat at the 0.15 mm copper clearance from another net: 14 KiCad `hole_clearance` errors
(0.2395 mm) on the routed board. `RuleEngine::router_hole_clearance()` is the board minimum raised to every applied custom
`hole_clearance` rule; every router check (`route::Obstacles`, the lattice margin, stitching reach, pair via spacing) uses
it. A rule with a condition or a layer is kept round every hole, which is conservative (rule 6), and a warning says so; the
DRC still checks it as written. Test `[rules]` ("custom hole_clearance rules").

Not done: rules whose condition uses `A.Net` (JLCPCB's "Hole to hole" between different nets, 0.5 mm) are still not
applied by the router or the DRC (the engine does not evaluate `Net`); KiCad found no such error on that board.

## 55. Why connections stay open, and strict searches from the crowded end (M20 C5, 2026-10-27, D143)

**The question** (doc 18 C5): of the connections the failing tier B-D boards leave open, which fail at a dense package, and why?
The 33 boards are `bench/sets/pcbench-bd-fail.txt`; the run is 10 M work per board, eight variants, KiCad judging (`c5-base`, 1,383
open, 1,368 unconnected items after KiCad's refill).

**Classification** (`tracemaker causes BOARD [--json FILE]`, `src/app/causes.{hpp,cpp}`; `bench/failure_causes.py` runs it over a
benchmark run). Every open connection of a routed board is routed again alone (one router, 2 M work) on copies of the board whose
routed copper is locked, each copy with other nets' copper removed in one region; its cause is the first copy on which it routes:

| Cause | The copy on which it routes | Meaning |
|---|---|---|
| `pin_cannot_escape` | none: the escape analysis (§35) on the bare board says the pin cannot leave its package | the footprint and the rules, not the routing |
| `through_traffic` | copper within 2 mm of an end removed, of nets with no pad on that end's part | other nets' tracks passing through the pin's fan-out region |
| `package_fanout` | all copper within 2 mm of an end removed (the part's own nets too) | the package's own fan-out |
| `channel` | the copper farther than 2 mm from both ends removed | a routing channel away from the pins |
| `near_and_far` | all other copper removed | both |
| `no_path_bare` | none at this work | the rules, keep-outs or the work budget |

A connection that routes alone on the board as it is ("routes as is", 63 of 1,383) was left by the order or the budget, not by
copper. "At a dense package" means an end on a package the escape analysis calls dense. Radius 2 mm: the scale of a package's
fan-out (EtherCAT at 1 mm moved 4 of 30 connections from `package_fanout` to `channel`). Records: `bench/records/m20-c5/causes.md`.

| Cause | Open | At a dense package |
|---|--:|--:|
| `through_traffic` | 444 | 204 |
| `package_fanout` | 335 | 264 |
| `channel` | 259 | 69 |
| `no_path_bare` | 182 | 64 |
| `near_and_far` | 51 | 34 |
| `pin_cannot_escape` | 49 | 49 |

Two more inner layers (`tracemaker layers`, routed at 10 M): 1,320 → 1,196 open, two boards complete. The largest class is copper
near the pins, the pins' own fan-out and other nets passing through it (779 of 1,320), and more than half of it is at dense packages.

**Where the work went** (`work-profile.md`, from each board's `route.json`): 17 of the 33 boards spend the whole budget in the strict
first pass and never negotiate; they hold 1,156 of the 1,383 open connections, and only 79 open connections in all were tried in
negotiation. Failed strict searches take 70 to 90 % of those budgets. A strict search whose *source* is boxed in is proved so in a
few expansions (the enclosure proof, `enclosed`); one whose *target* is boxed in floods its window first, then the reverse probe
(capped at 60,000 expansions) finds the target enclosed. The cheap proof depends on which end the search starts from.

**The fix: start from the crowded end** (`RouterOptions::crowded_source`, `route --crowded-source`). In the strict pass a connection's
search starts from the end with the higher crowding: the copper of other nets routed in this run, plus the pads of other nets of the
end's own part, within 1 mm of the pad's box (copper already on the input board is not counted: the routed-item index holds only this
run's). A boxed-in pin is then proved at once, and a pin that can be left by one narrow way is left that way instead of being
reached by a flood from the open end (test `[causes][route]`: 2,126 expansions against 395,412 on a pin in a 3 × 3 grid of its
part's pads).

| 33 failing boards, 10 M work | Open | KiCad unconnected | Better / worse boards | Clean |
|---|--:|--:|---|--:|
| base (`c5-base`) | 1,383 | 1,368 | | 0 |
| pin halo: 2 pitches per step within 0.3 mm of another part's pad, for nets without a pad on it | 1,394 | 1,378 | 6 / 9 | 0 |
| strict searches capped at 100,000 expansions | 1,422 | 1,407 | 6 / 15 | 0 |
| strict pass stops at 70 % of the budget, negotiation gets the rest | 1,536 | 1,521 | 1 / 16 | 0 |
| crowded source, routed copper only, all variants | 1,217 | 1,203 | 18 / 9 | 1 |
| crowded source, routed copper and own pads, all variants | 1,204 | 1,188 | 19 / 8 | 1 |
| **crowded source in variants 1, 5, 6, 7 (the default)** (`c5x-fail`) | **1,220** | **1,204** | 18 / 6 | 1 |

The halo, the cap and the share move work around without proving anything sooner, and lose. The polish pass (`--polish`) was worse on
three boards of the first few tried and was not run on all.

**Why half the portfolio.** In all eight variants the crowded source lost two boards of the 59 tier B-D boards that the 0.9.0 run
finished clean (`pcbench-bd-clean`, at 10 M work 44 of them are clean in KiCad's judgement): AmpOne and bumps, one connection each.
Each portfolio variant runs with the whole budget and keeps its own result, and `route.json` records every variant's routed count,
so every subset of the eight could be scored from the two runs without routing again. On the 71 boards first finished (33 + 38),
the four variants 1 ("fast bends, shortest first"), 5 ("cheap vias"), 6 ("cheap crossings, escape plan") and 7 ("dear vias") keep
nearly all of the gain and lose no board. Variants 0, 2, 3 and 4 search from the first end as before; `--crowded-source` turns it on in
all of them, and the hidden `--no-crowded-portfolio` restores the old portfolio. Checked with the real binary afterwards:

| Set | Base | Default (variants 1, 5, 6, 7) | Better / worse boards | Clean |
|---|--:|--:|---|---|
| 33 failing boards, 10 M (`c5x-fail`) | 1,383 open | 1,220 | 18 / 6 | 0 → 1 |
| 59 boards clean in the 0.9.0 run, 10 M (`c5x-clean`; 21 of them were not used to choose) | 69 open | 46 | 5 / 1 | 44 → 46 |
| mid tier, 11 boards, 20 M (`c5x-mid`; not used to choose) | 1,306 open | 1,093 | 7 / 2 | 0 → 0 |
| quick tier, 30 boards, 1 M (`c5x-quick`; not used to choose) | 32 open | 24 | 4 / 0 | 25 → 26 |

No board in any set gained a KiCad error. The worse boards lose one to four connections (E3 Pcb six); the two mid-tier boards one
each. The subset is the smallest of the ties with the fewest open connections and no complete board lost (`portfolio_subsets.py`,
`portfolio-subsets.md`); on the mid tier alone a different subset scores a little better, so it is not a precise optimum.

Records: `bench/records/m20-c5/` (README, causes, runs).

## 56. Pin swap: what the freedom would be worth (M20 C2, 2026-10-27, D141)

`bench/pin_swap.py` measures an upper bound before any pass is built. Groups of pins are taken as swappable by construction
(assumption A73), not from the design: a connector's signal pins (reference J, P, CN, CON or X; one pad type and size; not a supply,
ground or differential-pair net; the net's only pad on the connector), standing for a connector wired to interchangeable GPIO, and
the resistors of a resistor array (RN/RP, 4, 8 or 16 pads; a resistor moves as a unit, either way round). An oracle assigns the
group's nets to its pads by a minimum-cost assignment of the distance from each pad to the nearest pad of its net elsewhere
(Kuhn 1955, the Hungarian method). A minimum Euclidean bipartite matching has no crossing pairs, so the group's own ratsnest
untangles. The swapped board permutes the pads' own `(net ...)` nodes; everything else is byte-identical.

| Set | Boards | Ratsnest of the groups | Open connections | Vias | Length | Clean (KiCad) |
|---|--:|---|---|---|---|---|
| Failing tier B-D boards with a group, 10 M work | 20 | 0 to −12 % | 982 → 978 (5 better, 5 worse) | 3,548 → 3,434 | 102.2 → 101.3 m | 0 → 0 |
| Quick boards with a group, 1 M work | 10 | 0 to −19 % | 27 → 26 (2 better, 1 worse) | 228 → 224 | 8.56 → 8.51 m | 7 → 6 |

The median change in open connections is 0 on both sets; doc 18's condition for building the pass ("only if a median gain is
clear") is not met, and the proposal-only pin-swap pass is not built. The order of connector pins is not what leaves connections open
on these boards (§55 says what does); free assignment buys about 3 % of vias. Records: `bench/records/m20-c2/`.

## 57. `--si-rules` closes the audit loop: return stitching of critical nets (doc 18 B3, 2026-10-27, D144)

The reference-return audit (§42) and the return-path stitching pass (§39.3) were two commands; `--si-rules` routed the critical nets
with their three rules (§44) and reported void crossings without places. Now, with `--si-rules`:

1. After routing, the audit runs on the critical nets. Each layer change it finds with no closure and the same reference net on both
   sides makes that net a return-path stitching target of that reference net at 5 mm, the audit's own radius (the catalogue's 5.08 mm
   would leave a stitch the audit does not count).
2. The stitching pass runs with those targets added to any from `--stitch-vias return` and the component rules, as a transaction: its
   vias are kept only if no net has more unconnected items with them after a refill.
3. The audit runs again. The critical-net report (log, `--json` `critical_nets`, the run report) carries `missing_stitches` per net and
   in the totals, `missing_stitches_before_stitching`, and a warning per place: each unstitched layer change with its layers, its
   position in millimetres and why (no via of the plane net within 5 mm; two different reference nets and no capacitor between them;
   no reference copper on one side), and each void whose return detour is over 2 mm, with its layer and position. At most eight places
   per net are listed, then a count.

`--no-si-stitch` turns step 2 off. A change between two different reference nets needs a capacitor between them, which is a placement
decision: it stays a warning. A layer with no plane copper near the via cannot be fixed with a via either.

The audit at a layer change also changed: a signal layer whose trace is only a stub from a pad to its via can lie wholly over the
via's own antipad, which left that layer with no reference by coverage and reported "no reference copper on one side" between two
solid planes. At the via, such a layer now takes the adjacent layer (N+1, then N-1) that has copper within 2 mm of it.

Test `[pour][route][critical]` ("route --si-rules stitches the critical nets' layer changes the audit finds without a return via"): a
four-layer board, CLK from an F.Cu pad to a B.Cu pad between GND planes on In1.Cu and In2.Cu, the nearest GND pin 10 mm away: one
unstitched change before the pass, a GND via beside it after, none in the audit; with `--no-si-stitch` the warning names the place.

On the plane tier (`bench/records/m21-b3`) the critical nets' layer changes are nearly all closed already by the GND pads and stitching
the boards carry: one change on StickHub stays open, and it has no plane copper on one side. The pass matters on boards whose critical
nets change layers far from any plane via.

## 58. KiCad 10 tuning profiles: per-layer width (doc 18 B1, 2026-10-28, D145)

KiCad 10 lets a project define tuning profiles (Board Setup → Tuning Profiles), stored in the `.kicad_pro` as
`tuning_profiles.tuning_profiles_impedance_geometric`. Each profile has a name, a type (single-ended or differential) and, for each signal
layer, a track width and pair gap in nanometres, its reference layers and a propagation delay, plus via delays. A net class names its
profile in its `tuning_profile` field. The engine read none of it.

**Reading.** `read_design_rules` reads the profiles (`model::TuningProfile`) and each class's `tuning_profile`, Default's included.

**KiCad's rule.** KiCad's DRC engine (`pcbnew/drc/drc_engine.cpp`) compiles each class's profile into implicit rules. They come before
the custom rules, so a `.kicad_dru` rule overrides them. On each layer with a width, the class's tracks have exactly that width:
`track_width` with min = the larger of the width and the board minimum, and opt = max = the width, under the condition
`A.hasExactNetclass('C') && A.Layer == 'L'`. A differential profile constrains only the pair nets (`&& A.inDiffPair('*')`) and fixes their
gap the same way. When that gap is below the class clearance, it adds a clearance at the gap for `AB.isCoupledDiffPair()`. The rules
carry the severity of `tuning_profile_track_geometries`, which is `ignore` unless the project sets it. `read_design_rules` adds the width
and gap rules in the same place (`CustomRule::implicit`) with that severity, so the engine's DRC judges a board as KiCad does.

What KiCad 10.0.6 does, measured with `kicad-cli` (rule_parity cases `tuning_profile_*` and `static_exact_class_*`, and the boards in
`bench/records/m21-b1`), differs from the source in three places, and the engine follows the measurement:

- **An ignored rule still decides.** At `ignore`, a profiled track below the board minimum is not reported either: the profile's rule
  is the one that decides the track's width check, and it is ignored. The DRC now takes `track_width`'s severity from the last matching
  rule (`RuleEngine::track_width_severity`).
- **`hasExactNetclass` matches only in KiCad's own rules.** In a user's rule it never matched, whether alone, under `&&` or in a
  `track_width` rule, while the profile's rules with the same text did. The engine evaluates it only in implicit rules (renamed
  internally when compiled). In a user's rule it stays one of the functions taken as false (the table in §27).
- **The coupled clearance covers tracks only.** On RoyalBlue with a 0.15 mm profile gap under a 0.2032 mm class clearance, KiCad
  passed the coupled tracks at 0.15 mm but reported a half's track 0.19 mm from the other half's connector pad. With the same gap set
  on the net class instead, the pad passes. The engine's reader does not add the coupled rule (it does not evaluate
  `isCoupledDiffPair`). The route job sets `NetClass::tuning_pair_gap`, which relaxes only the halves' tracks against each other
  (`RuleEngine::clearance`, `route::pair_rule`). Pads and the pair's vias keep the class clearance, or the class's own pair gap.

**Routing.** The router has one width per net (doc 15 §15). A profiled class is routed as follows:

- *Single-ended.* At the widest width the profile gives on the board's layers, so every clearance holds at any of the widths. After
  routing, each track of the class's nets is narrowed to the profile's width on its layer, in `run_route_job`. Narrower copper cannot
  break a clearance, and a track keeps its ends. The step is judged like the other after-route passes: it is dropped if a net has more
  unconnected items with it.
- *Differential.* A pair's gap changes with its width when the centrelines stay put, so narrowing would leave the inner layers at the
  wrong gap. The pairs are routed at one layer's width and gap: a layer the class's SMD pads are on (a pair kept off its pads' layer
  could not leave them), then the geometry most of the profile's layers share, then the first. A `disallow track` rule for the class's
  pair nets keeps them off every layer with another width or gap. Their uncoupled pieces take the same width, and the tracks of the
  two halves may sit at the profile's gap (above).

The profile is applied whatever the severity of KiCad's check: it states the impedance the designer wants, and the check is only
whether KiCad reports a miss.

The log names each profile and its route width. `--json` has `tuning_profiles`: the class, the profile, the route width and its layer,
each layer's width and gap, the layers kept clear, and the tracks narrowed. A class naming a profile the project does not define is
warned about (KiCad's `missing_tuning_profile`) and routed with its class width.

**Not used yet.** The delays (per layer and per via) and time-domain tuning: they belong to B2's length and skew matching. The profile's
reference layers are not used: the audit (§42) finds the reference copper itself.

Tests `[tuning]`:

- "tuning profiles: read from the project and compiled into KiCad's width rules, with its severity": a four-layer project with profile
  MS (0.15 mm on the outer layers, 0.1 mm inside) for class FAST. The profile is read and four implicit rules are compiled. At
  `error`, a 0.25 mm CLK track on F.Cu is one `track_width` error and a 0.15 mm one is none. At `ignore`, neither is reported, nor is a
  track below the board minimum. A user's rule with `hasExactNetclass('FAST')` selects nothing, and the same rule with
  `A.NetClass == 'FAST'` selects the track.
- "route: a profiled net has its profile's width on each layer": CLK from an F.Cu pad to a B.Cu pad, with a track keepout across the
  outer layers so that it crosses inside. Every track is 0.15 mm outside and 0.1 mm inside, and the written board has no
  `track_width` error by the project's own rules.
- rule_parity (`tests/integration/rule_parity`, frozen KiCad 10.0.6 verdicts): `static_exact_class_track` and
  `static_exact_class_case` (a user's `hasExactNetclass` selects nothing), and `tuning_profile_width` and `tuning_profile_ignored` (six
  tracks of a profiled and an unprofiled net: five `track_width` errors at `error`, none at `ignore`). All 220 cases match.

On two plane-tier boards given profiles (`bench/records/m21-b1`; KiCad 10.0.6 with the check at `error`, 3 M work, soft zones), KiCad
adds no error. On RoyalBlue (8 layers), 68 inner tracks are narrowed to 0.2 mm, and with only the single-ended profile the routing is
the same as without profiles: 125/147, with the same count in every variant. The USB pair profile (0.15/0.15 mm outside, 0.1/0.2 mm
inside) keeps the pairs on the outer layers and costs five connections (120/147). plane_smd: 48/49 either way, with no inner signal
tracks to narrow.

The profile rules set widths and pair gaps, never a clearance, so they do not switch the router to exact checks
(`RuleEngine::needs_exact_routing`). Before that was fixed, a profiled board routed without its distance fields.

**Rejudged (B2, same night).** The B1 fixtures above wrote their net settings at schema 4. KiCad migrates such settings and gives
every class an empty tuning profile (`migrateSchema4to5`), so KiCad checked no profile at all and "adds no error" was vacuous. With the
fixtures at schema 5 (`bench/records/m21-b1/runs/b1-v5`), the first build had 20 `track_width` errors on plane_smd (0.15 mm neck-downs),
97 on RoyalBlue with both profiles and 175 with the single-ended one. Three fixes followed (§59):

- A class that names no profile takes Default's, as KiCad does (`addMissingDefaults`), so RoyalBlue's USB pairs fall under SE50.
- A single-ended profile also sets the class's pair width.
- Profiled nets get no neck-down, because the profile's width is also KiCad's minimum.

The reader now also drops the profiles of schema-4 settings, with a warning, as KiCad does. After the fixes, plane_smd routes 48/49
with no added error. RoyalBlue drops from 125/147 to 102/147 with the single-ended profile (every Default net now keeps 0.25 mm on the
outer layers and 0.2 mm inside, with no neck-down at fine-pitch pads) and to 104/147 with both profiles. Neither has a `track_width`
error. The pair profile leaves 5 `diff_pair_gap_out_of_range` errors, which §59 explains. "Narrowing is free" no longer holds: the
earlier 125 came from the judge that read no profile.

## 59. Time-domain matching: delays as KiCad 10.0.6 measures them (doc 18 B2, 2026-10-28, D147)

KiCad 10 measures a net's length and propagation delay in `LENGTH_DELAY_CALCULATION` (`pcbnew/length_delay_calculation`). A
`length` or `skew` constraint given in ps or fs is compared with the delay. The engine read the units but measured lengths its own
way, ignored time rules, and had no tuner aiming at a delay.

**Measurement** (`drc/length.hpp`, `drc::net_length`). This is a port of 10.0.6's calculation, with its quirks:

- *Pieces.* A net's tracks and arcs, in file order, are chained where ends meet. In 10.0.6 a chain grows at an end only where exactly
  one other line end remains, on the same layer, and the first line of each chain is taken out of the search first. On a branched net
  the result therefore depends on the order KiCad visits the lines, which is the order of their addresses (a `std::set` of pointers).
  KiCad master merges only at simple two-end joints.
- *Vias.* A via counts when its span is used: a line ends at its centre or strictly inside its disc, or a pad it touches is on the net
  (an SMD pad on its copper layer, a through-hole pad on its footprint's side). Its height is the stackup distance between the outermost
  layers used (doc 05 §38's `via_heights`, moved to `drc`). A via joining one layer only is a stub: counted, with no height. Without
  "use height for length calculations", vias count for nothing.
- *Clipping.* A chain end inside a via's disc is replaced by a straight line from the via's centre to where the chain crosses the
  disc's edge. A chain end exactly on a pad's position is clipped at the pad's outline.
- *Rounding.* Segment lengths are rounded to the nanometre and arc lengths are truncated. A layer's delay is its delay per mm times the
  length in mm, truncated to the attosecond. A via's delay is the profile's override for its signal and via layers (upper layer first),
  else its delay per mm times its height, and only with time-domain tuning on. A pad's die delay counts only when the net has a profile.

**Check** (`drc.cpp`, `check_lengths`). This is KiCad's matched-length test:

- Every pad, track, arc and via is grouped by the last rule giving it a `length` or `skew` constraint at its layer, then by net. Each
  group is sorted by net name.
- A length outside the window is reported on its minimum first. A rule in ps compares the delay.
- Skew is measured against the net with the most length or delay. In 10.0.6 that net is measured against itself too, so a minimum skew
  always fails on it (KiCad's QA board shows exactly that one violation). `within_diff_pairs` pairs each net with its partner.
- A rule at severity `ignore` is skipped.

**Net classes, as 10.0.6 resolves them** (`DesignRules::classes_of`). A net's effective class is built from every class that matches
it. Default joins when the matched classes leave any of ten fields unset (clearance, track width, via and microvia sizes, pair width
and gap, wire and bus width), or when none of them has a tuning profile and Default has one. Such a composite is named "A,Default", so
`hasExactNetclass('A')` misses it. `hasNetclass('A')` is true when any constituent is named exactly A; it is now evaluated, and was
taken as false before. A class with an empty profile takes Default's. Net settings older than schema 5 lose every profile when KiCad
migrates them, and the reader does the same and warns. A missing schema version means no migration.

**Coupling check** (`drc/coupling.hpp`, `check_diff_pairs`). This is a port of KiCad's diff-pair coupling test, which the engine did
not have, so `diff_pair_gap` rules were not checked at all:

- A P track and an N track on one layer are coupled where their lines are exactly parallel (a zero integer cross product) and not
  collinear, and their projections overlap. The pair is skipped when anything else on the layer crosses the line between their nearest
  points, apart from tracks and vias touching the coupled ends and pads that either track leaves.
- The gap is the centreline distance minus the half widths, with KiCad's rounding. It must lie within the rule, with the DRC epsilon.
- Items are grouped by pair and rule names under KiCad's key comparator. Its quirk keys an item twice when both a gap and an uncoupled
  rule apply, so the gap errors are reported even then. `diff_pair_uncoupled` compares the longer half's track length minus the
  coupled length.
- Arc pairs are not coupled (the router writes no arcs).

A tuning profile's pair gap is a rule with min = max = gap and no uncoupled limit. Every parallel stretch of the two halves that can
see the other must therefore be at exactly the gap, which includes stretches far apart with nothing between them.

**Routing** (`Router::tune_delays`, after `tune_lengths` and `tune_skew`). Each net with a `length` rule in ps is tuned into its window.
A meander raises the delay by the delay per mm of the layer it is on, so only tracks on layers with a delay are candidates. The tuner
measures with the same calculation as the check, and its last meander is cut to fit. Then each `skew` rule in ps: the nets it groups,
or each pair with `within_diff_pairs`, are brought to within a quarter of the limit below the net with the most delay. Nets of a profiled
class are not necked down (§58). When the meanders do not fit, the tuner rips the routed connections in their way and routes them again (§61, D152).

**Pair names** (`drc::match_dp_suffix`, D149). Nets are paired as KiCad 10.0.6's `MatchDpSuffix` pairs them:
- From the end of the name, digits and underscores are skipped. The next character must be P or + (positive) or N or − (negative).
- The partner's name swaps that character, so `LVDS_N0_1` pairs with `LVDS_P0_1`.
- `inDiffPair('x')` matches the base, which is the name before that character. If the base ends in an underscore, it also matches the
  base without it. So `D_P1` is in `inDiffPair('D')` and in `inDiffPair('D_')`.

Before, the engine looked only at the last character and matched the whole name minus that character, or the whole name. Among the
4,143 fixture boards, only vme-wren (its DDR4 `DQS_P0..3`/`DQS_N0..3`) and one freerouting fixture pair differently. Pair routing,
the relaxed gap between pair halves and the DRC's pair polarity all use the same pairing.

**Routing around coupling errors** (`Obstacles::coupling_state`, D148). This applies when a pair net has a `diff_pair_gap` rule, not
ignored, with a minimum or a maximum on a layer. A new track of that net is then tested against each track of its partner on that
layer with the same coupling test as the check, the same epsilon included. A coupling out of range blocks the track if the partner
track is fixed copper. If the partner track was routed, it can be ripped up. The test is part of `segment_state`, so the exact check
at commit applies it to merged segments. The search also applies it to each lattice step of such a net, because otherwise a path
that the exact check rejects at the end is found again and again. When looking for something between the two tracks, the router does
not consider pad holes on layers that have none of the pad's copper. It is therefore stricter than KiCad there, never looser. Boards
without such a rule do not run the test.

**Results** (`bench/records/m21-b2`, KiCad 10.0.6 as the judge):

- *KiCad's QA board* `time_calculations` (copied into `tests/boards`): the six classes' delays match KiCad's to 0.01 ps, and the DRC
  reports the same single CLASS7 skew violation.
- *Length parity* on four demo boards (StickHub, RoyalBlue, interf_u, CM5_MINIMA_3), with a rule no net can meet so that both DRCs
  print every length: 329 nets were measured by both. 313 agree to 0.0001 mm and 12 more to under 1 µm. Four power or mesh nets differ
  by 0.04 to 1.58 mm (StickHub GND and +5V, RoyalBlue GND and /Debugger/D-), all branched inside vias, where 10.0.6's result depends on
  pointer order. A simulation of the merge in file order gave the engine's value on /Debugger/D-.
- *ddr8* (`bench/make_delay_boards.py`): a byte lane from a front controller to a back memory, with a 205–215 ps window, at most 3 ps
  of skew and 0.5 ps within the strobe pair. Before: 11 window and 9 skew errors. After: 17/17 routed and KiCad finds none.
- *interf_u* (four memory-data lanes, 2 layers, a 245–260 ps window and 3 ps skew) and *RoyalBlue* (the debugger USB pair, 0.5 ps
  within the pair), both 3 M work. The build before B2 left 4 window and 3 skew errors on interf_u and 1 pair-skew error on RoyalBlue.
  B2 leaves none, at the same routed counts (145/164 and 119/147). The engine's DRC gives the same verdicts as KiCad on all four
  boards (`timing-verdicts.json`). RoyalBlue's 119, against 125 without the rule file, is the exact-check mode that any custom rule
  other than a disallow turns on in this branch. D139, on its own branch, fixes that.
- *B1 rejudged* (§58): the five `diff_pair_gap_out_of_range` errors on RoyalBlue with the USB pair profile are found by the engine's
  DRC as well, at the same places with the same gaps. They are where the USB-C connector's interleaved D+/D− pads, 0.5 mm apart, are
  joined pad to pad and leave in parallel before the pair forms.
- *Routing around coupling errors* (`runs/couple-b1`, `runs/couple-b2`, same settings): RoyalBlue with the pair profile still routes
  104/147, with 353 tracks against 349. KiCad's five gap errors are gone. The other four B1 boards and the three B2 boards are
  identical to the runs before the change (routed counts, tracks, vias, added errors).

**Not done.**

- `fromTo()` is not evaluated, so length rules written with it (vme-wren) are unchecked.
- The bus tuner (§38) ignores ps skew rules.
- A net in two classes takes its parameters from the first.

Tests:

- `[length]`, four cases: the QA board's delays and its one skew violation; clipping, via span, a stub, and height off; layer, via and
  override delays with time-domain tuning on and off; ps parsing.
- `[coupling]`, four cases: pair names as `MatchDpSuffix` reads them; coupled stretch and gap, direction, diagonals; lines that meet,
  collinear, end to end, about 1 nm; and a routed pair whose pads are 2 mm apart under a 0.15–0.25 mm gap rule. With the rule
  ignored, the straight tracks break the rule; with the rule in force, the routed pair has no gap errors.
- rule_parity: `static_has_class_*` (four), `tuning_profile_inherited`, `tuning_profile_schema4`, and `diff_pair_gap`,
  `diff_pair_gap_ignored` and `diff_pair_uncoupled` (cross-stretch couplings, a shielded pair, and the doubled key). Two more with
  D149: `diff_pair_suffix` and `diff_pair_suffix_base`. All 231 cases match; the build before D149 fails `diff_pair_suffix`.
- `delay_tuning` (integration): ddr8 routed with the rules is clean by the engine's DRC and by KiCad; routed without them, it misses.

## 60. Vias and pads that remove unconnected copper (2026-10-28, D150)

KiCad lets a via or a through-hole pad drop its copper on the layers where nothing connects to it (the padstack's "remove unconnected
layers"). The engine read such a via as copper on every layer of its span. On boards that use the option it reported clearance and
shorting errors against copper KiCad does not have, filled zones around rings that are not there, and on vme-wren judged diff pairs
as hidden from each other by rings KiCad had removed.

**Reading** (`io/kicad/board_reader.cpp`). The mode is set token by token in file order, as KiCad's parser sets it: a via's
`(remove_unused_layers)` switches removal on, its `(keep_end_layers)` keeps the outer layers, its `(start_end_only)` keeps only them;
a pad's `(remove_unused_layers)` and `(keep_end_layers)` set the mode either way. `(zone_layer_connections ...)` lists the layers a
zone joins it on.

**Flashing** (`drc/copper.cpp`, `drc::flash_layers`). A layer of a via or pad that may lose its copper keeps it when the file says a
zone joins it there, or when a same-net track, arc, via or pad reaches it on that layer. As in KiCad's connectivity (`CN_VISITOR`),
the item is looked at as its hole on such layers: a track that touches the ring but not the hole does not keep the ring. A pad
reaches F.Cu to B.Cu if it is plated through and only its first layer otherwise; the items of the pad's own footprint, and two pads
whose layers are both conditional, do not count.

**Copper model.** A via or pad with bare layers is two items: its copper on the flashed layers, and a hole-shaped *bare part* on the
others, which KiCad's clearance test checks at copper clearance. The bare part has no connectivity of its own (its root and net are
the main item's) and is left out of the checks that look at copper (rings, widths, edges, keepouts, lengths, pairs, dangling); a
rule's `existsOnLayer` and area tests use the whole span.

**Zones** (`drc/refill.cpp`). Before filling, KiCad's filler works out again which layers a zone joins each via and pad on (the
highest-priority zone of the net that contains the hole there, with its accuracy and keepout quirks); the refill does the same on a
copy of the board. A same-net via that no zone joins on a layer is knocked out of the fill there like another net's.

**Router** (`route/obstacles.cpp`). A new track or via of the net does not flash a bare layer it did not plan to reach, so the router
keeps its own net clear of bare parts (and new vias clear of same-net rings that may be removed). This is stricter than KiCad, which
would flash the layer and connect them.

**Nearly parallel pairs.** KiCad couples two tracks whose lines do not meet (`!SEG::Intersect(..., lines)`). In line mode SEG
reports no crossing when the crossing point does not fit in 32 bits, so tracks a few nanometres off parallel are coupled (vme-wren's
DQS0 has two 45° stubs 10 nm off). `drc::couple` computes the crossing as SEG does and couples them too; the router uses the same
function.

**Tuning patterns.** KiCad's diff-pair coupling test (`isInTuningPattern`) leaves out tracks and arcs that are members of a tuning
pattern (a `(generated (type tuning_pattern) (members ...))` group): they are neither coupled nor counted in the uncoupled length. The
reader marks them, and the DRC and the router's coupling test skip them. vme-wren's DDR4 pairs have 89 tuning patterns.

**Results.** Four fixture boards use the option: vme-wren and jetson (KiCad demos) and two srj24 samples. None is in a bench tier.

On vme-wren (`bench/records/d150-padstacks`) the engine's DRC went from 22,362 clearance and 21 shorting reports, where KiCad
reports none, to 425 and 20. Those left have other causes: pad-to-track pairs judged at 0.125 mm where KiCad resolves 0.1 mm, and
shorts against copper graphics. With flashing, tuning patterns and nearly parallel pairs, its 28 coupling-gap errors and 6
uncoupled-length errors are KiCad's, values included. jetson still matches KiCad on the routing-relevant types. The eight B1/B2
boards with pair rules route byte for byte as before.

Tests:

- `[flash]`, two cases: modes read in file order and the layers flashed for a via with an inner track, a zone connection, no end
  layers, start-end only and none; the refill joining a GND via to its plane and filling up to a bare S hole, with no DRC errors.
- `[coupling]`, two cases: tracks in a tuning pattern are not coupled, members of a plain group are; DQS0's stubs 10 nm off
  parallel are coupled at KiCad's 1.8573 mm.
- rule_parity: `via_unused_layers` (four vias, each passed by tracks inside the ring's clearance and outside the hole's) and
  `diff_pair_tuning_pattern` and `diff_pair_near_parallel`. All 234 cases match; the build before D150 fails these three.

## 61. Delay tuning that makes room (2026-10-28, D152)

The delay tuner (§59) puts a meander only where nothing else is. When it runs, after negotiation and clean-up, the board's other
connections are all in place. On RoyalBlue54L-Feather-delay with D139, the extra connections took the room beside the USB pair. D+
stayed 2.7 ps short of D- against a 0.5 ps rule, and KiCad reported `skew_out_of_range`.

**`Router::tune_with_room`.** It applies to every delay window and every delay skew group or pair.

1. **Plain tuning first.** If the net ends in range, the step stops there.
2. **Start over from the untuned net.** The board goes back to the net with no meanders, because the small meanders of the plain
   attempt fill the free room.
3. **Try ripping at each height.** After both free sides of a meander, the tuner tries each side that only routed copper of other
   nets blocks. The rippable owners are those `segment_state` reports when routed copper is ignored. Those connections are ripped
   and the meander is placed.
4. **Who may be ripped.** A connection may be ripped if it is:
   - routed, and not implicit;
   - not coupled, and not a bus or bundle lane;
   - not of the net or of its pair partner;
   - of a net with no length or skew rule of its own.

   At most 16 connections are ripped.
5. **Route them again.** The ripped connections, and those of their nets that lose an implicit route, are routed again strictly, in
   connection order. Each gets the transaction cap. Together they get 400,000 work units beyond the spent budget (2 % of the time
   limit with `--time`).
6. **Keep or roll back.** The board is kept if the net is in range and all of them route again. Otherwise it goes back to the plain
   attempt's result.

**Result** (`bench/records/d152-room`, 3 M work, `--refill --soft-zones`). RoyalBlue54L-Feather-delay routes 125/147 with no added
KiCad errors. One connection is ripped and routed again, and D+ ends at 79.43 ps against D-'s 79.49 ps. The other B2 boards never reach
the step. Test: `delay_room` (it skips without `build/demos`).

**Open.** mm length windows, mm pair skew and the bus tuner do not make room yet.

The tuned copper is now also what the run writes (§74, D173, issue #60).


## 62. Search speed: late reachability proofs and output-preserving speed-ups (2026-10-29, D154)

**Where the time went.** gprof on five hard PCBench boards (logicbone, sbc, Teensy_test_layout, LeeChee, kitspace_d20), one
variant, 20 M work, CPU fields: the A* loop 27–57 % of CPU, cost-to-go fields on the CPU 14–33 %, legality checks most of the rest.
Every board spent the whole budget in the strict first pass. A few failed searches took most of it: 15 failures 77 % of logicbone's
budget, 108 failures 84 % of sbc's, 60 failures 91 % of kitspace_d20's. Successful searches expanded a median of 30–230 states. A
per-search log showed that most failures exhaust their region (no path exists) rather than hit the 3 M cap. On LeeChee 28 % of the
run was `point_in_polygon` on its 572-edge outline, called by the inside-board test in boundary cells. Records in
`bench/records/d154-speed`.

**What changed.**

| Change | Output | Effect |
|---|---|---|
| Late reachability proof (`--reach-after 100000`, `--reach-after-cap 10000`) | changes (exact; more budget left for the rest) | see below |
| CPU field: the six sweeps that change row, and the via step, run a row at a time without branches and vectorise (`field_cpu.cpp` gets `-ftree-vectorize -fvect-cost-model=dynamic` under GCC); the line-by-line version is `field_cpu_reference` | identical (fields and round counts; test) | field time about halved (logicbone 9.5 → 5.3 s at 20 M) |
| Inside-board test: the outline's and cut-outs' edges indexed by raster row; a point in a boundary cell is tested against its row's edges only (`Obstacles::inside_exact`, reference `inside_exact_linear`) | identical (test on a toothed outline with a round cut-out, points on edges and row boundaries) | LeeChee 27.6 → 18.2 s CPU; a `--global` run there 158 → 7.5 s (§19) |
| Per-class obstacle caches (`LazyCodes`) allocated in chunks of 4,096 codes on first write; unwritten chunks read as not computed | identical | memory per router 1.6 GB → 0.56 GB (Teensy), 1.65 GB → 0.44 GB (logicbone) |
| Target marks of a search in a reused buffer instead of a fresh array per search | identical | small |

**Late reachability proof.** The pre-check of §13 floods before a strict search; run on every search (`--reach-check 2`) it pays a
flood on searches that would have succeeded at once. The late proof instead runs only inside a strict search that has expanded
`reach_after` states without reaching its target. Two floods, forward from the sources and backward from the targets, take a cell in
turn, over the pre-check's moves (no bends, turn limits or costs; any via landing the A* allows, including on target cells of layers
without tracks). The backward flood enters a cell's neighbours when a planar move may enter the cell (it is a target or legal), and the
cell's other layers when a via may land on it. Both admit every path the A*
can find, so when one runs out before they meet there is no path. The search stops as an enclosure (the region did not touch the
window edge; when it is the target's, "boxed in (target)", which spares the reverse probe) or a window miss. When they meet, or
`reach_after_cap` cells are visited, the A* goes on as before: the floods only filled the legality caches it reads. Flood cells count
against `--work` at `--flood-work-pct`, as the pre-check's do. `--reach-verify` runs the A* on after every proof and counts paths it
finds: 0 on the five boards (the proof at 20,000 expansions, no cap: 389 proofs, 64 of them "no path"). Breakout boards keep the pre-check on
every strict search (D98), so the late proof does not run there.

One variant, 20 M work, routed connections:

| Board | before | trigger 100 k, no cap | 30 k, no cap | 100 k, cap 10 k (default) | 50 k, cap 10 k |
|---|--:|--:|--:|--:|--:|
| kitspace_d20_r0.1 | 228 | 256 | 256 | 259 | 259 |
| oskirby_logicbone | 804 | 873 | 858 | 883 | 883 |
| sbc_sbc | 310 | 334 | 334 | 341 | 345 |
| KiCad-Library_Teensy_test_layout | 1,090 | 1,080 | 1,056 | 1,093 | 1,093 |
| LeeChee_1800 | 1,010 | 991 | 895 | 1,010 | 1,010 |

Without a cap, floods on long searches that do succeed (they meet late) cost more than the proofs save on Teensy and LeeChee. With
the cap no board loses. The same result in less time: the old router needs 40 M work on logicbone (41.8 s CPU) for the 883 the new one
routes at 20 M (30.0 s); on kitspace_d20 80 M (56.9 s) for 259 (22.1 s); on sbc 40 M gives 329 (29.1 s) against 341 at 20 M (20.8 s).
At 10 M the new router routes more than the old one at 20 M on all three (250, 858, 327 against 228, 804, 310).

**Tiers** (KiCad 10.0.6 judge):

| Set | Budget | Before → after | Output | Route CPU |
|---|---|---|---|---|
| quick (30) | 1 M work, 8 variants | 26 → 26 clean, 99.3 % → 99.3 % | 30/30 byte-identical | 385 → 299 s (−22 %) |
| mid (11) | 20 M work, 8 variants | 7 identical; decelerator 620 → 630, LimeSDR 810 → 813, EEZ 549 → 570, logicbone 1,036 → 1,036 | 7/11 identical | 6,157 → 4,357 s (−29 %) |
| mid (11) | 60 s, 8 variants | 9,349 → 9,401 routed (6 boards up, 4 down, 1 equal) | – | – |
| B (40) | 120 s, 8 variants | 29 → 29 clean, 5,197 → 5,198 routed | 12/40 identical | 16,935 → 16,036 s (−5 %) |
| C (30) | 120 s, 8 variants | 16 → 17 clean, 9,529 → 9,537 routed | 7/30 identical | 19,254 → 18,476 s (−4 %) |

At 120 s, the boards that finish early mostly finish sooner (tier B APM-RPi-Shield 370 → 147 CPU s, avr_ledprojector 862 → 464; tier C
Apple-M0110 529 → 196, PocketBone 794 → 572), some later (Horticulture 363 → 444, PSLab 575 → 668): the portfolio stops when one
variant completes, and which one does first changes. Boards that use the whole 120 s route as many or more within noise. The `mid`
comparison prints `Gates: FAIL` for both runs alike: KiCad's DRC list is capped on LeeChee, LimeSDR and logicbone
(`bench/records/m16/README.md`).

**Tried and left off.**

- *Field only for long searches* (`--field-after N`): the A* starts with the octile bound and builds the field after N expansions,
  re-keying its open list. On logicbone 78 % of field work went to searches that ended in under 2,000 expansions, and at N = 2,000
  field time fell (logicbone 5.0 → 3.6 s), but total CPU rose (LeeChee 18.3 → 25.6 s, logicbone 21.3 → 25.8 s): without the field the
  A* spreads over more cells, and first visits to cells (legality checks) cost more than the field saved. Routed counts were equal.
- *Ties to the deeper state* (`--tie-deep`): on equal f, the larger g first. With the late proof, 20 M work: Teensy 1,093 → 1,095,
  sbc 341 → 333, others ±1. Not kept.
- *Compiler flags*: `-O3` with link-time optimisation instead of `-O2` (RelWithDebInfo) changed CPU time by about 1 % on four boards
  (output identical).
- *Open list as a vector with a heap of structs* (needed to re-key it): 4–8 % slower on sbc and logicbone than
  `std::priority_queue` of pairs; the open list stays a `priority_queue` whose container is reached for the re-key.

## 63. Finishing the last connections: end-game retry, pin rescue, plane fallback (2026-10-29, D155)

Items 1, 2 and part of 4 of the M22 plan (doc 18 §18). All of it is off by default, and with it off the output is byte-identical to
0.12.1 (the 30 `quick` boards at 1 M work, every routed `.kicad_pcb` compared). Records in `bench/records/m22-endgame`.

**What was built.**

- *End-game retry* (`--endgame F`, `--endgame-cap N`): when the main loop ends with connections open, the board is put back to its
  best state (only the connections whose copper differs are lifted) and the router gets F of the budget more. Each open connection
  that is not proved dead goes once more, shortest first, as a plain search capped at N expansions, then a pin rescue if it is boxed
  in, then the plane fallback. The result is kept only from the best state, so the clean-up stages still run.
- *Pin rescue* (`--rescue 2,4,8`, `--rescue-orders`, `--rescue-victims`, `--rescue-cap`, `--rescue-per-conn`, `--rescue-in-loop`):
  for a connection proved boxed in, the routed connections with copper within r of either end are lifted (none that are coupled,
  bus lanes, bundle lanes, first nets or bus nets for a plain net; a radius that would lift more than `--rescue-victims` ends it).
  The boxed connection is routed first. Each lifted connection whose old copper still passes the exact check gets it back unchanged;
  the others are routed again in seeded orders. It is kept only when all of them route; else everything is put back exactly. On failure
  the radius widens: this is the user's "widen and randomise the last traces", applied to what is ripped, not to the search's costs.
  By default it runs only inside the end-game; `--rescue-in-loop` also runs it in the main loop.
- *Informed pad-to-plane searches* (`--plane-informed`, `--plane-fallback-mm`): the A* to a zone uses the octile distance to the
  zone's box as its bound and may run the late reachability proof (§62) forward to the zone. When the search fails, the connection
  is planned from a nearby pad already joined to the plane, from another pad of the same group, or to another fill of the net.

**Measured.** The ten failing boards of the M22 study, 8 variants, 20 M work, routed connections (total of the ten):

| Arm | Routed | Against the base |
|---|--:|--:|
| base, 20 M | 7,175 | |
| pin rescue in the main loop (`--rescue 2,4,8 --rescue-in-loop`, first version: all victims re-routed) | 7,049 | −126 (Aleste −81, poncho −32) |
| end-game 0.1 (first version: ran only when the loop ended in its best state) | 7,178 | +3 |
| end-game 0.1 with rescue (same) | 7,180 | +5 |
| end-game 0.1, from the best state | 7,179 | +4 |
| end-game 0.1 with rescue, from the best state, old copper kept where it fits | 7,185 | +10 (poncho +4, MonApollo +4) |
| **base, 22 M: the same budget as the end-game arms** | **7,193** | **+18** (Aleste +11, LeeChee +4, MonApollo +3) |

One variant, 10 M work: teensy-fx 167 (base), 167 (end-game), 167 (with rescue), 170 (11 M); poncho 281, 285, 284, 282. The end-game
tries few connections (2 to 11 per run), and most fail. The ones left open at 20 M work are not the ones that "route alone on the final
board" in the study. Those came from 120 s runs that ran out of time before the first pass was over; at a fixed work budget the main
loop already routes them. In the main loop the rescue lost because its work came from routing. In the end-game it routes something (poncho:
2 of 5), but less than the same work spent on routing.

**Status.** Kept as options, off. At the same budget, more plain routing beats every arm here, which agrees with the study's warning that
moving budget to repair had lost before (doc 16 §11, `--polish`). The plane fallback rescued one of the PoE switch's five open plane
connections (C123.2 through C118.2's pad); it has not been measured on PCBench.

## 64. The last connections, developed on one board: via shove, fan-out hold, negotiation bounds (2026-10-30, D156)

M22 developed on one board, as the user asked: `mini_mass_prog_bench_prog_rig` (995 connections, 986 routed in every earlier arm).
Each change was tried there alone, and the other failing boards were run only at the end. Everything is off by default, and with it
off the output is byte-identical (the 30 `quick` boards). Records in `bench/records/m22-oneboard`.

**What the board showed.**

- The nine open connections are all on U2, a 0.5 mm QFN-44. Six are pins boxed in by their neighbours' fan-out within 0.25-1.25 mm.
  Three are INT nets about 450 mm long, boxed in at U2 in the first pass.
- More budget does not move it: 40 M and 60 M route 986. The first pass is the same at every budget. In negotiation, each open
  connection first retries strictly, which fails (25 M of 30 M at 40 M work). Its negotiated search then finds a path in 18 k-1.4 M
  expansions.
- Every negotiated success rips other long nets, which go back into the same pass, so the pass never ends. Bounded, the passes route
  986, 970, 966, 961, 958, 971, 969, 974: negotiation on this board loses.

**What was built.**

- *Via shove* (`--via-shove`, `--via-shove-mm`, `--via-shove-step`, `--via-shove-rings`, `--via-shove-trials`, `--via-shove-share`).
  KiCad's push-and-shove via move, as a repair step of the batch router: a boxed-in connection moves other nets' vias nearby, and only
  the tracks ending at them.
  - The nearest vias are lifted one at a time, then in pairs, and the connection is searched once without them (strict, capped).
  - If it routes, each via goes down at the nearest position on 6 rings of 16 where it and its re-drawn legs pass the exact check.
  - If no position fits beside the new route, the via is put at each position in turn and the connection searched round it.
  - Otherwise everything is put back.
  - It spends at most 5 % of the run's work budget. Unbounded, it routed 10 connections on kitspace_d20 and lost 41 through the
    budget it took from the main loop.
- *Fan-out hold* (`--fanout-hold`): each open pin's straight escape corridor is held by a placeholder track of its net through the
  strict pass. It is dropped when the pin is routed or the pass ends.
- *Negotiation bounds* (`--neg-strict-cap`, `--long-weight`, `--long-weight-mm`, `--pass-bound`): a cap on negotiation's strict
  searches, weighted A* (Pohl 1970) for long negotiated searches, and passes limited to what was queued at their start (PathFinder's
  iterations).
- *Items 3, 5 and 6 of the plan*: `--window-escalate` (one whole-board window after an edge miss), `--via-retry` (D153, after a cap
  miss only), `--escape-all` (the escape plan in every variant) and `--pin-via-pen` (a via in another net's dense-pin fan-out region
  costs more).

**Results.** On mini_mass the via shove routes 987: I2C_SCL, open in every earlier run, after an I2C_SDA via moves 0.45 mm. The fan-out
hold moves the failures between U2 pins (979-987). The negotiation bounds and items 3 and 5 leave it at 986.

On the ten failing boards (20 M work, 8 variants):

| Arm | Routed | Open |
|---|--:|--:|
| base | 7,175 | 624 |
| base at 22 M | 7,193 | 606 |
| `--via-shove` | 7,176 | 623 |
| `--via-shove --escape-all` | 7,197 | 602 |

No board gained DRC errors. One option at a time:

- `--window-escalate` cost Aleste 254 connections (15 whole-board windows take the budget).
- `--pin-via-pen 3` cost kitspace_d20 9 and poncho 1.
- `--escape-all` cost poncho 5, but lifts four of mini_mass's variants by 7-11.

**Status.** Kept as options, off. `--via-shove --escape-all` is the first M22 arm to beat the equal-budget control, by 4 connections,
which is within per-board noise. The gate (15 % fewer open connections) is not met.

What is left on mini_mass is fan-out:

- Five U2 pins are boxed in by their neighbours' tracks, not vias. Lifting the vias alone or in pairs does not free them.
- The three INT nets route only in a negotiation that loses more than it gains.

Both point at item 8, planning a package's escapes and via sites together, rather than more local repair. Moving tracks would need
the search to accept points as endpoints, and pin rescue (§63) showed that the re-routed neighbour is then the one boxed in.

## 65. Fan-out heads: the designer's escapes laid before routing (2026-10-30, D157)

M22 item 8, developed on `mini_mass_prog_bench_prog_rig` like §64. Its open pins are on U2, a 0.5 mm QFN-44. Their neighbours'
escapes and a ring of vias 1-2 mm out box them in.

**The oracle.** The designer's copper near U2 was put into the unrouted board as fixed copper (variant 6, 20 M work):

| Copper put in | Routed |
|---|--:|
| none (base) | 986 / 995 |
| all within 5 mm | 969 / 973 (it completes 22 local connections itself) |
| only the parts touching one pad (escape heads) | **990 / 995** |
| only the parts joining two or more pads | 967 / 973 |
| straight 5 mm stubs from every pin | 978 / 989 |
| the same, no GND/+5V pins | 983 / 993 |

The escape heads alone are worth four connections, and straight stubs do worse than nothing. The designer keeps each side straight,
or bends its pins in staggered 45-degree bundles toward their destinations. A side stays straight where its bundles would run into
the parts beside the package: on U2 the top pins' destinations are more sideways than the left pins', yet the top runs straight.
Angle rules alone failed: always bending gave 983-984, bending past 60 degrees 986-987.

**The heads** (`--fanout-heads MM`, route/fanout_heads.hpp). Before the obstacles are built, each perimeter pin of a package with
pins on all four sides (24 or more) gets a head on its pad's layer, MM past the package.

- Along a side the pins split into a block that turns toward the low end, a straight block and a block that turns toward the high
  end. This is ordered escape with one bend (Kong, Yan and Wong, ASP-DAC 2010). A pin turns when its destination is more than 30
  degrees off the side's normal.
- Turning pins bend from 0.3 mm past the pad, each 0.1 mm further out than its neighbour toward the corner, so parallel diagonals
  keep track plus clearance apart.
- Each side is laid both ways and keeps the way with more head length.
- Each leg stops where the exact check refuses it, and a cut head ends 0.5 mm short of the obstacle.
- No head for:
  - nets with a zone;
  - pins whose nearest off-package pad of the net is within MM (local connections);
  - copper that would come near other copper of the net (so a head joins nothing).

The heads are fixed copper of their net while the board is routed: other nets go round them, and the pin's own route runs over its
head. They are not routed copper, so they are not written out. Each route runs pad to pad, so leaving them out disconnects nothing.

**Results on mini_mass.** `--fanout-heads 5` routes 989 of 995 and `--fanout-heads 3` 988; the base routes 986. Adding
`--via-shove` keeps 989. The KiCad DRC of the output adds nothing. Still open:

- RESET (U2.13);
- USB_D- (U2.3);
- +5V C1-R6;
- the three INT nets (about 450 mm), which fail on the search budget, not on escape.

**On the ten failing boards** (8 variants, 20 M work) `--fanout-heads 5` routes 7,175, the same as the base. The base at 22 M routes
7,193 and `--via-shove --escape-all` 7,197. Of the six boards that get heads, two gain 3, one is unchanged, and three lose 1-3.
Adding `--via-shove --escape-all` gives 7,190.

**Status.** Off by default; with it off the output is byte-identical. What a side of a package should do is decided here from free
head length alone. That fits U2 on mini_mass and not the packages of CoreOne, EtherCAT and poncho.

**CoreOne oracle.** The same oracle on CoreOne's U801 (a 0.4 mm QFP-128) routes 785 of 806 with the designer's single-pad copper,
against 787 of 807 for the base; our heads on U801 alone route 786. There, 51 of the designer's 70 heads end at a via within 3 mm,
so the escapes are fan-out vias rather than F.Cu runs, and even they do not help. No better rule for the heads could win on that
board, so the work stopped. A single variant moves by up to 10 connections between arms with the same best-of result, so the -1 to
-3 per board above is within that spread (records: `bench/records/m22-oneboard/heads/coreone`).

## 66. Throughput after M22: where the work goes, and small fields on the CPU (2026-10-30, D158)

M22 ended with every repair landing within a few connections of the base given about 10 % more work (§63–§65). This section measures
where a run's work and time go, on one board of each kind. Records: `bench/records/m23-throughput`.

**Where the work goes** (one variant, 20 M work, every search logged with `TM_DEBUG_CONN` set empty; `searches/`).

- **mini_mass is not held back by work.**
  - The first pass ends at 15.8 M.
  - In pass 2 the six boxed-in U2 connections get negotiated paths cheaply.
  - One strict search for LED1 then spends 6 M at the per-search cap.
  - 40 M and 60 M work route the same 986 (§64).
  - With strict searches in negotiation capped (`--neg-strict-cap 200000`, 40 M), the three INT nets' negotiated searches spend
    27 M at the 3 M cap. The next pass never starts.
- **Aleste is held back by work, and spends it usefully.**
  - It never leaves the first pass.
  - Routed searches take 57 % of the work and searches that reach the window's edge 26 %.
  - The larger-window retry after such a miss routes 40 of 131 connections, at about 64 k expansions each. The run's rate at its end
    is about 4.5 connections per million, so the retry pays for itself.
  - Predicting every failure exactly would be worth about what 2 M more work gives (+11).

**Where the time goes** (gprof, Aleste, one variant, one thread, CPU fields; `profile/`). The shares are approximate:

| Part | Share |
|---|--:|
| fields | 17 % |
| legality against routed copper | 25 % |
| the A* loop | 15 % |
| fixed-copper codes | 8 % |

gprof charges the samples of clones such as `cell_cost [clone .isra.0]` to the symbol before them. In the flat profile
`add_long_stub` stands for `cell_cost`.

**Small fields on the CPU** (D158).
- **The costs.** Since D154 the CPU field costs about 72 ns per cell. The GPU costs about 26 ns per cell plus about 8.5 ms per
  field.
- **The rule.** A field with fewer than `gpu_field_min_cells` cells (500,000) is computed on the CPU. The two give identical fields,
  so the routes are the same.
- **The gain.** At 20 M work with eight variants:
  - Aleste goes from 33.45 s to 29.55 s;
  - mini_mass goes from 85.89 s to 78.51 s.

  Both outputs are byte-identical, and so are all 30 quick-tier boards.

**Negotiation on mini_mass** (`negotiation/`).
- **At 20 M** negotiation gets only 4.3 M.
- **With more work.** Capping its strict searches and trying one window size (`--neg-strict-cap 200000 --soft-attempts 1`) routes
  986 at 40 M and 988 at 80 M.
- **Putting the cap-limited connections last in later passes** changed nothing, since the three INT nets spend their work in pass 2,
  before any requeue. It was removed.
- **The 988** fails on other U2 pins than the base. The room around the package decides, as the fan-out heads showed (§65), not
  the order of negotiation.

## 67. Thin tracks, real vias: the cut test of a routed topology, and pads as they are (2026-10-30, D159)

**The question.** If a board is routed with impossibly thin tracks and the tracks are thickened afterwards, when does the thickening work?
Relax, route, legalise (§41.3) is this idea at 60 % of the clearance. It completed srj20 boards that hours of search had not, and it lost
509 connections on the failing PCBench boards (doc 10 §11.3). Its legaliser could not tell a topology that cannot fit from a push that got
stuck. Records: `bench/records/d159-thin-cut`.

**The cut test** (`tracemaker cuts BOARD [--json F] [--clearance MM] [--max-gap MM]`, `route/cut_test.{hpp,cpp}`).
- **The theorem.** Cole and Siegel, and Leiserson and Maley (STOC 1985), show that a one-layer routing can be moved to meet the rules,
  keeping its topology, exactly when every cut has room. Gao, Jerrum, Kaufmann, Mehlhorn and Rülling (1988) give it for continuous geometry.
- **The cuts.** For every two features (pads, vias) in sight of each other on a copper layer, up to 2 mm apart, the cut is the shortest
  segment between their copper (between two facing edges, the middle of their overlap).
- **Its wires** are the crossings of the routed centrelines, less pairs of crossings of one wire whose loop with the cut encloses no feature
  (the wire can be pulled out).
- **Its need** is the sum of the widths and of the rule clearances between neighbours (the rule engine's, so classes and custom rules
  count). Copper of one net may overlap.
- **s\*** is the smallest (gap − widths) / clearances over cuts with a wire or a via: the factor the clearance could be scaled by.
- **Via room.** Vias are features of the topology. The via room test lets a via that fails a cut move anywhere in its cell (it may not cross
  a cut between two pads). If no position keeps it clear of the pads with the wires the topology puts between them, no geometry with this
  topology meets the rules: a proof.
- **Limits.** Both are necessary conditions only: wire-to-wire spacing away from features, zones and the edge are not cuts.
- **No false alarms.** On 405 boards that KiCad judged clean (the full tier A-D runs and the srj19/srj20 record runs), there is no
  over-full cut with a wire in it and no via without room (423,870 cuts). Over-full cuts between two pads with no wire are the board's own
  spacing (9 boards); s\* leaves them out.

**What thickening needs on srj20.** The six boards complete at 0.06 mm (`bench/results/diag-c006`), judged at 0.10 mm:

| Board | Wires between pads | Vias without room | Legaliser (D104) |
|---|---|--:|---|
| 071 | all fit | 0 | legal |
| 104 | all fit | 0 | legal |
| 039 | all fit | 0 | projection 2 pairs left, LP legal |
| 103 | all fit | 0 | 3-5 pairs left |
| 048 | all fit | 2 | 4-6 pairs left |
| 072 | all fit | 2 | 9-11 pairs left |

- The thin tracks never took a gap between two pads that cannot hold them.
- The four vias without room each sit in a ball-grid cell with a track between the via and a pad. The cell's diagonal is 0.622 mm; a via and
  a track need 0.3 + 0.12 + 3 × 0.1 = 0.72 mm.
- Both legalisers (projection and the LP prototype) left their violations exactly at those four vias. On 103 and 039 nothing is proved:
  what is left there is the legaliser's.

**Two options built on it** (both off by default):
- `--ramp-vias-real`: the relaxed stages of a ramp lower the clearance of tracks only. Anything against a via keeps the board's clearance
  (`DesignRules::via_clearance_extra`, added by the rule engine to every clearance that involves a via, and by the legaliser).
- `--ramp-cut-prune`: before a warm start is legalised, the cut test's proofs drop routes, which are then routed again, so the legaliser does
  not push their neighbours about. It drops the routes whose vias have no room. For each cut between two pads that cannot hold its wires
  (pads do not move), it also drops enough of the routes through the cut. The choice is greedy: the route that crosses most of the cuts still
  over-full goes first, and each wire freed gives back its width and a clearance.

**On srj20 neither option helps** (048 and 072, `--relax --variants 16`, one hour each):

| Board | base | `--ramp-vias-real` | `--ramp-cut-prune` |
|---|--:|--:|--:|
| 048 (74) | 72 | 72 | 72 |
| 072 (81) | 75 | 74 | 75 |

The prune was identical to the base round by round: no hand-over of those runs had a via without room. On PCBench, with pads as they are (below), the pad-cut prune fires at the final hand-over. ardfpga dropped 2 routes and still completed
(214/214). d20_tri dropped 40 routes (43 over-full pad cuts, s\* 0.717) and finished at 360 against 375 without it: routing them again cost
more than letting the legaliser try. It stays off. Real vias make stage 1 route fewer
connections (048: at most 72 instead of 74), so the thin sketch loses what made it useful. On these ball-grid boards the binding limit of
thin-then-thicken is via room per cell, and these two blunt options do not get around it.

**Where relax lost on PCBench: the legaliser's pads.**
- **The topology fitted.** The cut test on relaxed (stage 1) solutions of four failing PCBench boards, judged at the next stage's rules,
  found nothing over-full (s\* 1.17-1.76). The legaliser still left 136-354 pairs too close and dropped a third of the routes at each
  hand-over.
- **The cause.** The legaliser modelled every pad as an axis-aligned sharp rectangle, a rotated pad as the bounding box of its rotated
  rectangle. d20_tri has 526 of 669 pads at non-right angles and 657 rounded rectangles. poncho has 182 rotated pads and 170 ovals. The
  boxes overlapped legal tracks, the legaliser pushed them, and the pushes made real violations.
- **The fix** (`route/legalize.cpp`, on by default, `TM_LEGALIZE_BBOX_PADS=1` for the old model). A pad is a rectangle in its own frame,
  turned by its angle and grown by its corner radius (a rounded rectangle's, or half an oval's width). An offset pad's copper is centred
  on its copper. Chamfered, trapezoid and custom pads stay rectangles. A vertex inside its own pad that the sweeps moved so far that its
  track's end no longer touches the pad's copper goes back, so the track stays connected. A first version reset every vertex that
  left the copper, even by less than the track's half width, and lost 24 connections on 21 boards (d20 375 -> 356) without a
  disconnection to prevent. Test: `tests/test_txn.cpp`, "a rotated pad is a rotated rectangle and an oval an oval".
- **The first hand-over.** d20 went from 1452 pairs too close before and 274 of 427 routes kept to 0 pairs and 427 of 427. poncho went
  from 834 pairs and 245 of 373 to 42 -> 0 and 379 of 379.

**The 33 failing PCBench tier B-D boards** (doc 10 §11.3's set; 100 M work, eight variants, relax as 5 rounds of 20 M; KiCad-judged;
`bench/records/d159-thin-cut` section 6):

| Arm | Routed (of 16,935) | vs base | Better / worse | KiCad-clean |
|---|--:|--:|--:|--:|
| base (main, no relax) | 16,166 | | | 2 |
| `--relax`, bounding-box pads (main) | 15,683 | −483 | 8 / 16 | 3 |
| `--relax`, exact pads (this change) | 15,925 | −241 | 8 / 15 | 5 |
| `--relax --legalize-subdivide 0.1`, exact pads | 15,955 | −211 | 10 / 13 | 5 |

- Exact pads halve what relax loses against the current base: −241 instead of −483 connections.
- `--legalize-subdivide 0.1` (§46) adds 30 (12 boards better, 1 worse) for about 10 % more CPU. On srj20's six stuck boards at the same
  budget it is neutral (404 and 404 of 453, 2 better and 2 worse), so `--relax` does not turn it on by itself. Add it by hand on boards
  with many rotated or rounded pads.
- Relax with exact pads completes five boards (serial_gw, teensy-fx, multisensor, ardfpga, mxalps). The base completes two of those.
- Taking the better of base and relax per board gives 16,208 routed (+42) and five clean boards.
- Relax still loses on most large boards. Its five rounds are mostly spent at relaxed rules, and the final hand-over to the board's rules
  is where the legaliser now stalls. On poncho the cut test finds no over-full cut there (s\* 1.167). The legaliser leaves 71 track-to-track
  and pad-corner pairs short by 0.02-0.04 mm in one dense area, and 14 routes go.
- No arm added a DRC error. Quick tier: 30 of 30 routed boards byte-identical to main (the legaliser runs only with `--relax` and
  `--legalize`). With srj20's axis-aligned rectangular pads, relax output is byte-identical to before (sample039).

**What this says about "always 100 %".** The cut condition is a cheap, exact-enough certificate (no false alarm on 405 boards). Used as a
diagnosis, it turned "relax loses on real boards" into a modelling bug and showed that on ball grids the thin sketch fails only at vias.
The next steps it suggests:
- room-aware thin routing, where each cell's via room is counted while routing ("thin geometry, thick accounting"), not blanket real-clearance vias;
- a realizer for the final hand-over that does better than projection where the cuts say there is room;
- relax as a rescue after a plain run on the boards it completes (built, and on by default: §68).

## 68. The relax rescue: escalation by default (2026-10-30, D160)

> Since §71 (D163) the rescue has two passes: relax from the plain run's routes, then from nothing.

**Why.** A plain `tracemaker route` runs the portfolio and stops. Relax (§41.3, with the pads of §67) completes boards the plain run does
not, but loses on most others, so it is no default on its own. The better of the two per board is: +42 connections and five clean
boards against two on the 33 failing PCBench tier B-D boards (§67).

**What it does** (`app/route_job.cpp`). When the plain run leaves connections open and `--relax` was not given, the board is routed again
from nothing with `--relax`. The result that `route_result_better` prefers stands (more routed, then fewer vias, then shorter copper). A
tie keeps the plain result. Then the advisor (doc 17), the refill repair (§36) and the passes run on what stands, as before.
- **Budget.** The rescue gets `--time` again (as the advisor's re-run does) and, with `--work`, rounds of at most 20 M work that add
  up to `--work`. Since D163 there are two passes, so a board left open can take three times `--time`, plus the stages after routing
  (`bench/run.py` stops a board at 4 × `--time` + 120 s, D182). A complete board never gets a rescue.
- **Why its own time.** Without `--work`, the plain portfolio uses all of its 120 s on hard boards: on ardfpga, teensy-fx, poncho and
  serial_gw it was still working when the limit came (two passes on poncho). Splitting the time would give the plain run less on exactly
  those boards.
- **Off** with `--no-rescue`. Only `tracemaker route` has it; placement's routing and `tracemaker session` do not.
- **Reported.** The run summary has `rescue` (`routed_before`, `routed_after`, `adopted`, `seconds`, `rounds`, `round_work`), the
  log says what happened, the viewer gets `rescue` stage events, and `bench/run.py` keeps the summary per board. A rescue's variants
  are in `variants` with `"stage": "rescue"`.

**Measured** (`bench/records/d160-rescue`):

The 33 failing PCBench tier B-D boards (100 M work, eight variants, KiCad-judged):

| Arm | Routed (of 16,935) | vs plain | Better / worse | KiCad-clean | CPU s |
|---|--:|--:|--:|--:|--:|
| plain (main) | 16,166 | | | 2 | 64,062 |
| `--relax` alone (D159) | 15,925 | −241 | 8 / 15 | 5 | 60,232 |
| default with the rescue | 16,208 | +42 | 8 / 0 | 5 | 110,958 |

- Every board is the better of the plain run and relax: the counts equal the maximum of the two arms on all 33, and the plain part
  is byte for byte the plain arm's.
- The rescue ran on the 30 boards left open and was kept on 12: eight routed more (serial_gw, ardfpga and teensy-fx complete clean;
  CoreOne +17, V2X +6, MonApollo +5), four as many with fewer vias or shorter copper.
- No board added a DRC error. CPU is up 73 % on this set, where every board is left open; a board that completes pays nothing.

- Quick tier (`--work 1000000 --variants 1`): the rescue ran on the 19 boards left open and was kept on 8: +11 connections, 12
  clean boards against 11 (C-BISCUIT completes), 22 of 30 boards byte-identical, gates pass. Each rescue took 1-3 s.
- Test: `tests/integration/round_options.py` (the rescue runs when a board is left open, `--no-rescue` turns it off, a rescue that
  does not win leaves the output byte-identical to the plain run's, and the result is never below the plain run).

## 69. Why a connection is open: pins the fixed copper walls in (2026-10-30, D161)

**Why.** A run that leaves connections open says so, but not whether any router could have done better. The router's own `boxed_in`
reason means its last searches found no way out, which includes the routed copper of other nets. A user needs to know which open pins
cannot be connected as the parts are placed (move a part or change a rule) and which are open through congestion (more search, or the
relax rescue of §68). Doc 20 §2.4.

**The proof** (`analysis/escape_proof.{hpp,cpp}`). A track of width w whose centre keeps w/2 + c from every item of another net lives in
the free space of the plane less those items, each grown by its own w/2 + c (the configuration space of a disc; Lozano-Pérez 1983).
Around the pin (1.5 mm beyond its copper), on each of its copper layers:
- **Walls.** The board's fixed copper of other nets is marked on a 10 µm grid: pads, existing tracks and vias, zone fills, copper
  graphics, holes (with the hole clearance), the board edge. Each wall carries the clearance the rule engine gives for that pair.
  Copper that overlaps the pin itself is no wall: it is the pin's own pour, or a short already there.
- **Flood fill.** The flood starts from the cells a track touching the pin could start from (within w/2 of its copper) and is
  8-connected. It gets out when it leaves the window or touches other copper of the net.
- **Vias.** A via is checked on every copper layer, including hole-to-hole spacing. It counts if it fits in the space the track
  reaches, and in the pin's own pad only with `--via-in-pad`.
- **Soundness.** A cell counts as free when its centre is within half a cell diagonal of being free, so the sampled free space is a
  superset of the true one. "Walled in" is therefore a proof; "gets out" is no promise.

**The three answers.** A pin walled in for its class's track and via is checked again with the board's minimum track width and via
(KiCad's DRC checks those; a class's sizes are defaults, not limits):
- **Proved** (`enclosed`): walled in on every layer even for the minimum track, and no minimum via fits. Nothing but a change to the
  placement or the rules connects it. The message names the walls, nearest first, and says whether a via in the pad would fit.
- **Class only:** a narrower track gets out (the message gives the widest one, a neck-down), or a smaller via fits.
- **Router's settings only:** walled in only by zone fills (`--soft-zones` routes through them and refills afterwards) or by net-less
  copper graphics on the pin, a designer's pour (`--soft-copper-graphics` gives them the net of the pads they touch).
- Anything else is open through congestion.

**Where.** `tracemaker route` checks the end pins of every connection it leaves open (at most 400 pins) after the run. The log has
"why open" lines and the summary has `why_open` (`pins`, `walled_in`, `neck_down`, `soft_only`, `congested`, `via_in_pad`, and `proved`
with each pin's walls and message). `--no-why-open` turns it off. The log ends with "next:" lines (the summary's `why_open.next`): what to try, by why
the pins are open. Move a part or change a rule for proved pins. Name `--soft-zones` or `--soft-copper-graphics` for pins those free.
Check the neck-down settings for class-only pins. Suggest more search or more copper layers (`--try-layers`) for congestion. Design
changes are offered, never made (doc 20 §2.5). `tracemaker walled BOARD [--pin REF.NUM]` checks a board before
routing: every pad of a net with more than one pad, or the pins named. It is read-only and does not change the routing.

**Measured** (`bench/records/complete-routing/escape`):
- **No false alarms.** On the inputs of the 405 boards that benchmark runs left KiCad-clean (tiers A-D, srj19, srj20), every pin was
  connected under the rules. Of their 41,810 pins none is proved walled in (`legal-sweep.tsv`). The first version judged a pin at its
  class's track width and raised six alarms on wavegen: the +3V3 pins are walled in for 1.02 mm but a 0.85 mm track gets out, and the
  router had necked them down. Hence the minimums.
- **The 33 failing PCBench tier B-D boards** (the rescue run's open connections, D160): 727 open connections with 1,341 end pins.
  - 0 are walled in by the placement.
  - 8 are walled in only for their class's track (OtterPill, DronPi, sizif ×5, Teensy).
  - 14 are walled in only by the router's settings, all on E3: the board's net-less copper polygons (an EasyEDA import's pours) cover
    the pins. A run of E3 with `--soft-copper-graphics` leaves none of them open (`e3-soft.log`).
  - 1,319 are open through congestion. These boards come with their designers' routings, so all are routable as placed; the router's
    `boxed_in` on them is congestion.
- **Cost:** about 19 ms per pin (one thread). 579 pins of poncho take 13 s; the 65 open pins of a short E3 run took 1.8 s.
- Test: `tests/test_escape_proof.cpp` (`[escape_proof]`): a pin in a ring of eight pads. A tight ring is a proof, with a via fitting only
  in the pad. A ring with 0.3 mm gaps is walled in for 0.12 mm tracks but freed by a 0.1 mm neck-down, and is a proof when the
  minimum is 0.12 mm. A ring with 0.4 mm gaps does not wall the pin in.

## 70. The realizer: the legaliser's last hand-over solved at once (2026-10-30, D162)

**Why.** Relax hands its routes over to the real rules through the projection legaliser (§41.3, §67), which moves one pair at a time. On
poncho's last hand-over it leaves 71 pairs short by 0.02-0.04 mm, the same after 3000 sweeps, although the cut test finds room
(s\* 1.167). Two clusters: a ladder of about 20 parallel tracks, each a few µm short, that has to shift together, and a track in a
1.4 mm channel that needs a bend. Doc 20 §2.3.

**What it does** (`route/legalize.cpp`, after the sweeps, only when pairs are left). Sequential quadratic programming:
- Each round linearises the constraints within 0.05 of their target at the current positions (gradients by the envelope theorem). It
  solves the elastic QP min ½|d|² + M Σ s subject to g + a·d + s ≥ 0 and s ≥ 0, with every move d inside its node's box and a trust
  region ρ.
- The QP is solved by dual coordinate ascent (Hildreth 1957): one multiplier per row in [0, M], the box kept by clipping, 200 passes,
  rows in a fixed order. It needs no LP solver and is deterministic.
- A round is kept if the exact recheck finds fewer pairs, or as many but less deep, and the outline still holds. Otherwise ρ halves.
- Up to 20 rounds (`LegalizeOptions::realize_iters`, 20 by default; `TM_LEGALIZE_REALIZE=N` for experiments, 0 = projection only).
  Every result still goes through the router's exact check before it is committed.
- **Judged by what the router keeps** (`route/router.cpp`). The realizer counts only the pairs it models. Zones, keep-outs and custom
  rules are left to the exact check, and its larger moves can cost routes there: on uC3Moy it took 9 pairs to 5, but the subset of
  routes the exact check keeps went from 40 to 39, and the quick tier's gate failed. So when the realizer ran, the router also
  legalises by projection alone and computes the conflict-free subset of both results. It keeps the realizer's only if that keeps
  more routes; a tie keeps the projection's. The second legalisation runs only when the sweeps leave pairs.

**Prototypes** (`bench/records/complete-routing/realizer/`, doc 20 §2.3). On poncho's dumped problem, linear programs (HiGHS) and this
QP both leave 7 pairs (2 with a larger move box); a penalty method and an augmented Lagrangian leave 92. Hard linearised constraints are
what make the difference.

**Measured** (`bench/records/complete-routing/runs`):

| Set | Without | With the realizer | Better / worse | Clean | CPU s |
|---|--:|--:|--:|--:|--:|
| poncho, last hand-over (pairs left) | 71 | 7 | | | |
| 33 failing PCBench B-D, `--relax` (routed of 16,935) | 15,925 | 15,940 (+15) | 5 / 0 | 5 / 5 | 60,232 / 67,272 |
| srj20's six stuck boards, `--relax` (of 453) | 404 | 411 (+7) | 4 / 0 | 0 / 0 | 13,533 / 11,741 |

- The two `--relax` rows were measured before the realizer was judged by the routes kept (below). srj20's six, run again with it:
  411, board for board the same. Quick tier with it: gates pass, 0 boards worse (§71, `bench/records/complete-routing/quick`).
- The CPU difference goes both ways (shared machine). The realizer runs only when the sweeps leave pairs.
- In the default run it acts through the relax rescue (§68). Per board, the better of the plain run and the realizer's relax run is
  16,210 on the 33 boards, against 16,208.

## 71. Two rescue passes: warm, then fresh (2026-10-30, D163)

**Why.** The rescue of §68 routes the board again from nothing. Starting relax from the plain run's routes instead (warm; they are legal
under the real rules, so under relaxed ones too) keeps what the plain run got right and spends the budget on what is open. Doc 20 §2.2.

**Measured** on the 33 failing PCBench tier B-D boards (100 M work, eight variants, KiCad-judged; `bench/records/complete-routing/runs`):

| Rescue | Routed (of 16,935) | vs fresh | Better / worse | KiCad-clean | CPU s |
|---|--:|--:|--:|--:|--:|
| none (plain) | 16,166 | | | 2 | 64,062 |
| fresh (D160) | 16,208 | | | 5 | 110,958 |
| warm | 16,259 | +51 | 14 / 5 | 4 | 86,304 |
| best of the two per board | 16,280 | +72 | | 6 | about 133,000 |

- Warm wins more often (kept on 22 boards against 12) and costs less, but it loses serial_gw and teensy-fx by one connection each,
  where fresh completes them clean. It completes Teensy_test_layout, which fresh does not.
- Neither is better on every board, so both run.

**What it does** (`app/route_job.cpp`). `--rescue-mode both` (the default) runs the warm pass first. If connections are still open, the
fresh pass follows. Each pass has its own budget (§68) and is kept only if `route_result_better` prefers it to the best so far.
`--rescue-mode warm` or `fresh` runs one pass. The summary's `rescue` has `passes` (mode, routed, adopted, seconds), and variant rows
carry `rescue_mode`.

- Cost: a board left open after the warm pass is routed three times. Without `--work`, a default run can take three times `--time`. A
  complete board pays nothing.
- The realizer (§70) was not on in these runs. With it, both arms gain a little (§70).
- Test: `tests/integration/round_options.py` checks the order of the passes (on its board: warm 26, fresh 27, kept).

## 72. Obstacle caches: one per set of class values, bounded in memory (2026-11-03, D169)

**Why.** Issue #54: a board with 83 net classes (one per impedance pair) took 181 GB with 8 variants, since each class (and track width)
had its own fixed-obstacle cache per router, and nothing bounded their total. D154 made the caches grow only where searches go, but
classes with equal values still each computed the same codes.

**What it does** (`route/router.cpp`, `cache_for`).

- A cache is keyed by what its codes depend on: the class's clearance, diff-pair gap and tuning-pair gap, the track width, and the via
  diameter and drill. Classes with equal values share one, as the nets of one class do. A custom rule whose condition reads class names
  (`NetClass`, `hasNetclass`, `hasExactNetclass`) keeps them per class (`RuleEngine::class_names_seen`).
- `--class-cache-mb` (default 2048 MB per router, 0 = none) bounds them. Past it, the caches used longest ago are freed. A freed cache
  keeps its probe net, so its codes come back the same, but the cost-to-go fields only use codes already known, so a run that reaches
  the bound may route differently; it stays deterministic. A `note:` line in the route log gives the number of evictions.

**Measured** (`bench/records/issue54/`; 3 M work, two variants, two threads, CPU fields). Each board was routed with its own classes
and with every net in a class of its own with the same values, as WholeBoard wrote them:

| Board, classes | Engine | Peak memory | Wall time | Fixed-copper checks | Output |
|---|---|--:|--:|--:|---|
| interf_u, 2 | main | 886 MB | 37.8 s | 3,140,539 | A |
| interf_u, 175 (one per net) | main | 1,185 MB | 48.8 s | 5,284,040 | A |
| interf_u, 2 | D169 | 892 MB | 37.1 s | 3,140,539 | A |
| interf_u, 175 | D169 | 885 MB | 37.0 s | 3,140,539 | A |
| interf_u, 175, `--class-cache-mb 20` | D169 | 841 MB | 40.4 s | 3,569,848 (17 evictions) | A |
| StickHub, 1 | main / D169 | 296 / 297 MB | 29.6 / 30.0 s | 681,412 | B |
| StickHub, 48 (one per net) | main / D169 | 305 / 297 MB | 28.8 / 29.3 s | 869,604 / 681,412 | B |

The split boards route exactly as the originals on both engines; D169 makes the same caches for them as for the originals. The bounded
run here also gave the same output, but its expansion count differs, as the fields knew fewer codes.

## 73. Preferred directions per layer by name, and a 45-degree penalty (issue #66, 2026-11-08, D174)

**Why.** `--layer-dir-pen` / `--layer-dir-swap` (§40, D98) give even layers one direction and odd layers the other, so a two-layer board
has two choices. Hand-routed boards use other conventions (quanln's study in the issue: of 13 boards, F.Cu mostly horizontal on 6,
vertical on 1, mixed on 7). And a 45-degree step costs nothing against either direction, so the penalty turns orthogonal runs into
diagonal zigzags: on relaymini the 45-degree share grew from 31 to 37 % on F.Cu and from 42 to 50 % on B.Cu. Design from quanln
(GitHub @quanln), who proposed both options.

**What it does** (`route/layer_limits.cpp`, `layer_pref` and the planar moves in `route/router.cpp`).

- `--layer-dir F.Cu=v,B.Cu=h` (`h`, `v` or `none` per layer; names as for `--layer-cost`, §29) replaces the parity: named layers get
  that direction, layers not named get none, `--layer-dir-swap` has no effect (a warning says so). Its strength is `--layer-dir-pen`;
  if that is not given, 0.3 pitches per step on any board, not only on breakout boards.
- `--layer-diag-pen P` or `--layer-diag-pen F.Cu=P,...` (0 to 100; a bare value is every layer's, named layers override it): every
  45-degree lattice step on that layer costs P pitches more. Independent of the directions.
- Both are integer costs added in the search's planar move, like the parity penalty (rule 2). The cost-to-go fields (CPU and GPU)
  do not include them, so they stay lower bounds and nothing on the GPU path changes; no new GPU code.
- **Smoothing keeps them.** Path smoothing (pull tight, in the clean-up after the search) replaced runs by a 45-degree segment and a straight one whatever
  they cost, which undid the diagonal penalty on the test board. With `--layer-dir`, an explicit positive `--layer-dir-pen` or a
  diagonal penalty on the layer, a shortcut is taken only if its direction cost is not above the run's, and the two orthogonal corners
  are candidates too, cheapest first. The automatic strengths (D98's breakout boards, the seeded portfolio variants: negative values)
  keep the plain smoothing, so default runs do not change.
- An unknown layer name is a warning and its entry is ignored (a convention may name inner layers a two-layer board does not have);
  a malformed entry, a bad value or a layer given twice stops the run before the board is read.

**Measured** on relaymini (`bench/records/issue66/`, 3 M work, two variants; F.Cu asked vertical, B.Cu horizontal, strength 1.0):

| Run | F.Cu 45° | B.Cu 45° | F.Cu against its direction | B.Cu against | Routed |
|---|--:|--:|--:|--:|--:|
| Default | 31.4 % | 42.2 % | – | – | 60/72 |
| `--layer-dir F.Cu=v,B.Cu=h --layer-dir-pen 1.0` | 36.8 % | 49.6 % | 0.6 % | 1.4 % | 61/72 |
| ... `--layer-diag-pen 0.6` | 27.4 % | 35.2 % | 8.6 % | 9.9 % | 63/72 |
| ... `--layer-diag-pen 1.0` | 25.5 % | 22.9 % | 8.1 % | 10.3 % | 62/72 |

With both options unset the output is byte-identical to main (relaymini, and srj20 sample001 where D98's automatic directions are on).
`--layer-dir` naming the parity's directions gives the parity's output exactly.

**Limits.** One public board measured: whether a convention costs completion on other boards is not known (doc 16: the parity penalty
cost the quick tier 89.2 → 86.8 %), so both stay off by default. The coupled-pair search (§24) and the advice file (doc 17) do not use
them: advice runs as extra variants next to the plain ones, and a layer convention is meant for every variant. Track length grows (up
to 25 % at strength 1.0 on relaymini).

## 74. Tuned nets stay tuned (2026-11-08, D173)

**Why.** Issue #60: `delay_room` (§61) failed on main after D154. The router's tuning log said D+ was tuned to 78.44 ps against D-'s
78.50 ps, but the DRC of the written board measured D+ at 70.56 ps, 8.69 ps short of D- against a 0.5 ps rule. The soft-zone refill
repair and the clean-up were the suspects. Neither was the cause: with debug output after each stage of `app/route_job.cpp`, the
copper of D+ and D- came out of the router already untuned, and no later stage changed it.

**Cause.** The clean-up (§9: diff-pair recoupling, via optimisation, smoothing and then the tuners) runs only when the search ends in
its best state. When it ends away from it, the router returns the best state as it was snapshotted during the search: routed, but never
tuned. The tuning lines in the log came from other variants of the portfolio that did end in their best state. The winning variant (fast
bends, shortest first, crowded source) ended with 128 routed against a best of 129. Before D154 it ended in its best state on this
board. The late reachability proofs change which connections are searched, so it no longer does.

**Fix** (`route/router.cpp`, `wants_tuning`, `restore_best`). A board where the clean-up has tuning to do gets its best state back
before the clean-up when the search ended away from it. The router puts it back the way the end-game retry does (§63): only the
connections whose copper differs are lifted and restored. The clean-up and the tuners then run on the state the router returns.
"Tuning to do" means any of these:

- a net with a `length` rule (mm or time);
- a net with a `skew` rule, or a diff pair's skew constraint;
- `--pair-skew-mm`, or a component-rule pair skew above 0;
- buses (`--bus`, `--buses`).

Other boards keep the old behaviour, byte for byte. Running the clean-up on the best state of every board would change results
everywhere and needs measuring of its own (not done here).

**Guard on the stages after routing** (`app/route_job.cpp`, `drc::length_faults`). On a board with `length` or `skew` rules, these
stages are kept only if no net is further outside such a rule with their copper than without it:

- the soft-zone refill repair (§36);
- the thermal relief repair (§36.1), for each pad;
- the stitching vias (§39.3).

The distance outside a rule is measured as the DRC measures it on the written board (KiCad's length calculation, §59;
`DrcOptions::lengths_only` runs only those checks). A net that is in range counts as 0. These stages route or rip connections again,
or add vias, so they can lengthen or shorten a tuned net. A sub-router does not tune a skew group whose other members it did not route.
Widening and the tuning-profile narrowing change only widths, which KiCad's length calculation ignores, so they need no guard. On this
board no stage touched the pair: the guard did not reject anything.

**Result** (`bench/records/issue60/`, the B2 fixtures, 3 M work, `--refill --soft-zones`, 8 threads, judged by KiCad 10.0.6):

| Board | main | D173 |
|---|---|---|
| RoyalBlue54L-Feather-delay | 129/147, 37 unconnected, `skew_out_of_range` 1 | 129/147, 39 unconnected, none added |
| RoyalBlue54L-Feather-profile, interf_u-delay, interf_u-profile | as on main | byte-identical output |

On RoyalBlue54L-Feather-delay the best state is now cleaned up and tuned: D+ ends at 79.43 ps against D-'s 79.49 ps. The meanders cut
the soft fills once more, so the refill repair closes one connection to a zone instead of two. KiCad counts two more unconnected
items, with the same routed count; that is what meeting the rule costs on this board. Boards without length or skew rules are
unchanged by construction. Two quick-tier boards were checked byte-identical, and none of the 30 has a `.kicad_dru`.

**Tests.** `delay_room` passes again. Unit test `length faults: a stage that shortens a tuned net is worse` (`tests/test_length.cpp`,
runs in CI without `build/demos`): on KiCad's `time_calculations` board it halves a track of a net tuned into its 29.83-29.85 ps
window. It checks that the lengths-only DRC reports the full DRC's length and skew violations, that the cut makes the net a fault and
that `length_faults_no_worse` rejects it. The router fix itself has no CI test: a small board that makes the search end away from its
best state with a tuned net was not found. `delay_room` covers it where the demos are prepared.

## 75. Repair windows: finishing a partly routed board (issue #56, 2026-11-08, D172)

**Why.** Without `--reroute`, every track and via of the input is fixed copper. On a WholeBoard PoE switch routed 1186/1189 the last
pins stayed open ("fixed copper encloses the pin"): the neighbours' fan-outs wall them in and the router may not rip them. The only other
choice was `--reroute`, a fresh two-hour run. Staged flows hit the same wall: route some nets first (`--only-net`), then the rest with
that copper fixed.

**What it does** (`passes/repair.{hpp,cpp}`, called from `app/route_job.cpp` after the rescue and the advisor).

- For each connection still open, in the router's order, the *branches* of other nets with copper within r of either end pad (measured
  from the pad's edge) are lifted. A branch is the chain of tracks and vias of one net between two stops: a pad, a zone fill, an arc or
  copper graphic, or a junction where three or more tracks and vias meet. Track ends touch when an end point or the centreline lies
  within 1 µm, or the end lies in a via. Whatever the lift leaves dead goes too: a track with an end that touched copper and now touches
  nothing, or a via left with one contact. So no cut stub stays in the way (the user's manual cut at 2.5 mm left 11 open instead of 3), and
  a big net keeps the branches outside the window.
- The board is routed again by one router (the run's options, the open connection first), everything else fixed, on `--repair-work`
  (3 M) work. The attempt is a transaction (rule 4): it is kept only if no two pads that were joined come apart and fewer connections are
  open, counted per net on the router's connectivity. Otherwise the window grows (`--repair-window-mm`, default 1, 2, 4). A window that
  would lift more than `--repair-branches` (64) branches ends the growth; at most `--repair-conns` (64) connections are tried, and
  `--time` bounds the repair as a safety only. A kept attempt's own open list is the next one.
- Never lifted: locked tracks and vias (rule 6), tuning patterns, free vias, branches touching arcs or copper graphics, the open
  connection's own net, nets this run does not route, coupled pairs (`--diff-pairs`, component-rule pairs) and bus members.
- **`--repair auto`** (default) runs only on a board that came with unlocked tracks or vias, and only when connections are left open. A
  board routed from nothing here is unchanged: the router's negotiation could already rip that copper, and D155's pin rescue, which lifts
  routed copper in the same way, lost against the same work spent on routing (§63). `--repair on` runs it on any board, `off` never.
- The lifted input copper leaves the written board. `--emit-items` lists it under `removed`, and the KiCad plugin removes it from the open
  board in the same commit (nothing is changed if an item is not found). The summary has `repair` (attempts with radius, branches,
  tracks and vias lifted, open before and after, kept), and the viewer gets `repair` stage events.
- **Staged routing.** `--only-net` and `--skip-net` take patterns (KiCad wildcards or regular expressions, as net-class patterns;
  repeatable or comma separated), e.g. `route board.kicad_pcb --only-net '/USB_D*,/ETH_*' -o pass1.kicad_pcb`, then
  `route pass1.kicad_pcb -o pass2.kicad_pcb`: the second pass routes the rest, and its repair may lift pass-one copper near a pin that
  copper encloses. A net named exactly matches itself even when its name reads as a regular expression (`Net-(U1-Pad3)`).

**Measured** (`bench/records/issue56/`). Staged flow on the nine PCBench quick-tier boards where it leaves connections open: stage 1 routes
everything but the power nets (`--skip-net 'GND*,*GND,VCC*,VDD*,+*,*3V3*,*5V*,*VBUS*,*VIN*'`, 1 M work), stage 2 routes the board with that
copper fixed (one variant, `--no-rescue`, 5 M work). "Plain, same work" gives the plain stage 2 the repair's work on top of its own.

| Board (stage 2 connections) | Plain | Repair | Plain, same work | Attempts (kept) | Input tracks / vias lifted |
|---|--:|--:|--:|--:|--:|
| 655_testboard (32) | 25 | 32 | 27 | 5 (1) | 55 / 8 |
| breakout-boards_swd-and-uart (4) | 3 | 4 | 3 | 2 (1) | 13 / 0 |
| custom_cpu--ALU_custom_cpu--ALU (39) | 30 | 39 | 39 | 4 (4) | 21 / 1 |
| fan_controller_fan_controller (69) | 66 | 69 | 66 | 1 (1) | 12 / 1 |
| Hangul-Clock_Hangul (169) | 160 | 168 | 169 | 5 (3) | 3 / 0 |
| Inkjet__autosave-InkjetDriver (39) | 38 | 39 | 39 | 1 (1) | 4 / 0 |
| LogicBoxen_LogicBoxen (64) | 60 | 64 | 62 | 1 (1) | 21 / 1 |
| mosavr_pcie1x_backplane (54) | 48 | 53 | 54 | 10 (4) | 10 / 0 |
| uC3Moy_uC3Moy (17) | 16 | 16 | 17 | 3 (0) | 0 / 0 |
| **total (487)** | **446** | **484** | **476** | | |

KiCad 10.0.6's DRC (zones refilled) gives the same errors for all three arms of each board (the boards' own: outline, courtyards,
mask bridges, annular width), so the repair adds none; its unconnected counts equal the open connections above.

- Against the plain stage 2 the repair closes 38 of 41 open connections and never loses (it is a transaction). Against the same work
  spent on the plain run it is +8: better where pins are walled in (655_testboard, LogicBoxen, breakout, fan_controller), worse where the
  open connections only wanted more search (Hangul, mosavr, uC3Moy, one each).
- **Default flow** (the relax rescue on, as a plain `tracemaker route` runs; repair after it): 467 of 487 with `--repair off`, 486 with
  the default `auto`. The repair ran on the five boards the rescue left open and completed four (655_testboard, Hangul, custom_cpu,
  fan_controller); uC3Moy stays at 16/17. The rescue alone completes LogicBoxen, breakout and mosavr; on fixed copper it cannot lift.
- **The PoE switch** (rev6, 1186/1189, private; 2 M work for the plain run): **not finished.** The plain
  run plans 6 connections (soft zones) and routes 2; four stay open, all at the KSZ9897 QFNs (U10, U11). Around those pins a 1 mm window
  holds 26-40 branches of the neighbours' fan-outs (99-117 tracks), a 2 mm one more than 64; with windows of 0.2, 0.4 and 0.7 mm still
  9-22 branches. In every attempt (3 M and 10 M work) the router could not route all the lifted branches again, so none was kept
  (`poe6-*.log`). Dense fine-pitch fan-outs need more than a window and one router run: what each lifted connection needs is the
  room the others used, which is the whole negotiation the two-hour run did. The repair leaves such a board as it was.
- Cost: an attempt is one router run on the whole board: 1-6 s on the quick-tier boards, about 20-40 s on the PoE switch. Complete
  boards and boards routed from nothing pay nothing.
- Test: `tests/test_repair.cpp` (`[repair]`): a pin in a ring of another net's track is opened (the whole branch lifted, both nets
  joined, no DRC error, the 2 mm window the first that lifts anything, deterministic); the same ring locked is never lifted; a branch
  limit of 0 tries nothing. `kicad_plugin/test_offline.py` checks that the lifted copper is found on the open board.

## 76. Rules below the class: the pair phase and the price of a condition (2026-11-08, D170)

**Why.** Issue #53: with WholeBoard's JLCPCB rule `(condition "A.Type != 'Zone' && B.Type != 'Zone'") (constraint clearance (min
0.09mm))` under 0.15 mm classes, six of eight `--diff-pairs` variants on the 10-port PoE switch stopped at about 116 connections in
300 s (`bench/records/d139/`). Nothing sized from the class disagrees with the rule engine. The stalled variants were all still in the
coupled pair phase (§15) when the time ran out: about 116 is the pairs' own connections. The pair search checks every move exactly, and
the exact checks ask the clearance of every nearby item; evaluating the rule's condition each time (strings built, lower-cased and
wildcard-matched for both types, both orders) made the same work 55 % slower than an unconditional 0.09 mm rule. Without the rule the
phase only just fits in 300 s; on a loaded machine it does not fit either.

**What was built** (D170).

- Kind tables (`drc::RuleEngine`): a condition that reads only `A.Type` and `B.Type` is evaluated once per pair of kinds when the engine
  is built; `custom_min` (clearance, hole clearance, hole to hole, edge clearance, track width) reads the table. Same answers by
  construction; `use_kind_tables(false)` is the reference, compared over every item pair in the test "kind tables". On by default.
- `--pair-share X` (default 0, no limit): the coupled pair searches stop after X of the work budget (of `--time` without one), counted
  over every pair phase of the run; the pairs left are routed as single connections. Each pair attempt was already capped (§15); this
  caps the phase. Off by default (below).

**Measured** (`bench/records/issue53/`, `--diff-pairs --no-kb --no-rescue`; the PoE switch is WholeBoard's, not committed).

| Board, rule | Run | Before (main) | D170 | Output |
|---|---|---|---|---|
| PoE switch, non-zone 0.09 mm | 1 variant, 2 M work | 189 s | 86 s | same file |
| PoE switch, unconditional 0.09 mm | 1 variant, 2 M work | 122 s | 84 s | same file |
| StickHub (8 USB pairs, 0.15 mm class), non-zone 0.09 mm | 1 variant, 5 M work, `--soft-zones` | 31.8 s CPU | 21.0 s CPU | same file, 128/128 |
| StickHub, no rule | 1 variant, 5 M work, `--soft-zones` | 31.0 s CPU | 30.9 s CPU | same file |

Eight variants, 300 s, the PoE switch with the rule, the four runs at the same time on the shared machine:

| Engine | Connections per variant (0..7) | Best | Coupled pairs (best) | Work done |
|---|---|---|---|---|
| main | 96 96 160 96 96 1097 96 54 | 1,097 | 75 | 44.7 M |
| D170 | 126 140 660 140 140 1105 126 106 | 1,105 | 75 | 89.7 M |
| D170, `--pair-share 0.25` | 1027 1104 1029 1073 1034 1105 1111 1088 | 1,111 | 19 | 404.6 M |
| D170, no rule | 106 106 148 106 106 1090 106 86 | 1,090 | 70 | 80.8 M |

With the tables the rule costs nothing over no rule. `--pair-share 0.25` lifts every variant past 1,000, but the portfolio keeps only the
best, which then couples 19 pairs instead of 75: completion +6, coupling −56. Coupling is what `--diff-pairs` asks for, so the share
stays off. One variant at 5 M work: 88 → 126 connections with the share, 44 → 8 coupled pairs.

**Open.** The pair phase is slow per unit of work (every turn and via move is an exact check; only straight steps are memoised), so at
short time limits it still takes most of the run. Conditions that read nets or classes are still evaluated per call.

## 77. Coupled pairs: leg reach, protected halves, re-coupling past the budget, pad exits (issue #67, 2026-11-08, D175)

**Why.** Issue #67 (quanln, who also found the causes and designed the first two options in their fork): on a small 2-layer board
routed with `--diff-pairs`, the two long pairs ended 0-3 % coupled where the hand-routed board is 88-100 %. (1) The coupled section
must start within 2.5 mm of an end's pad midpoint (§15), and pads of other nets beside the pads left no legal start that near.
(2) Negotiation ripped one coupled half, the partner went with it (D50), and the clean-up re-coupling ran only on budget left over,
which a run that spends its budget never has. (3) End legs into 0402 pads flanked by GND pads: 82,450 goal candidates, none legal.

**What it does** (`route/router.cpp`: `route_pair`, `pair_leg`, `pad_exits`, `commit`, the clean-up).

| Option | Default | What |
|---|---|---|
| `--pair-leg-mm X` | 2.5 | The longest reach of the legs (the old clamp of §15). The pair search's window grows with it |
| `--protect-coupled` | off | A negotiated route that would rip a half of a coupled pair fails ("would rip a coupled pair half", reason `rip_limit`) |
| `--recouple-work N` | 2,000,000 | The clean-up re-coupling of split pairs may spend N work units past the search budget; under a time limit alone, the time that much work takes at the run's average rate. `0` = the old behaviour |
| `--pair-pad-exits` | off | Where no direct leg (straight, dog-leg, entry from behind) of a candidate is legal, the same shapes after a straight exit from the pad centre along one of 8 directions, to r + w, 2r + w or 4r + w (r half the pad's larger side). Legal exits are found once per pad and attempt; each check is work |
| `--pair-retry-leg-mm X` | 0 | A pair attempt that finds no coupled path is tried again with legs of up to X, then with pad exits; pairs the first attempt couples route as without it |

With `--recouple-work 0` and the other options at their defaults the output is byte-identical to the router before (20 boards).

**Measured** (`bench/records/issue67/`: 18 PCBench pair boards of §15 and two KiCad demos, 69 pairs, `--work 30000000`, one variant,
KiCad 10 DRC). On the 18 PCBench boards:

| Options | Pairs ≥ 80 % / ≥ 50 % / > 0 % of 60 | Median share | Routed of 2,403 | KiCad errors added |
|---|---|--:|--:|--:|
| before | 19 / 33 / 47 | 60 % | 2,248 | 0 |
| `--pair-leg-mm 4` | 15 / 29 / 45 | 47 % | 2,248 | 0 |
| `--pair-leg-mm 6` | 11 / 33 / 46 | 58 % | 2,248 | 0 |
| `--protect-coupled` | 16 / 30 / 44 | 51 % | 2,245 | 0 |
| `--recouple-work 2000000` (default now) | 20 / 34 / 48 | 65 % | 2,248 | 0 |
| `--pair-pad-exits` | 15 / 30 / 46 | 50 % | 2,249 | 0 |
| `--pair-retry-leg-mm 6` | 19 / 35 / 47 | 60 % | 2,250 | 0 |

- A longer fixed reach loses coupling on these boards: the search takes the first legal goal candidate, and a far one comes up
  first (hub 92 → 74 %, USB-C-Screen-Adapter 87 → 0 % at 4 mm). It is what quanln's board needs (CHG_D 0 → 90.4 % at 6 mm, by their
  measurement), so it is an option, and `--pair-retry-leg-mm` is the form that leaves coupled pairs alone. That retry coupled no
  public pair by itself; its failed attempts only shift the rest of the run's budget.
- Protecting coupled halves cost 3 connections and 2 clean boards and lowered coupling on balance (quanln: 3 more open connections).
- The re-coupling allowance changed 2 of 20 boards, both for the better (PmodHDMIIn's third pair 4 → 29 %, USB-C-Screen-Adapter's L2
  0 → 89 %), with equal completion and DRC. It replaces the reserved tenth that §15 dropped: it comes after the budget, so routing gives
  up nothing for it.
- Pad exits are mixed (PmodHDMIIn 112 → 116 routed, RaspberryPi-PoE's second pair 24 → 73 %; USB-C-Screen-Adapter loses coupling on
  four pairs and two connections).

**Cause 3.** Pad exits are the simple model of a pad's legal entry directions: a straight run out of the free side, then the usual
leg. The unit test (a pair whose pads are walled in on three sides) couples only with them. Whether they couple USB_D_MCU on
quanln's board is not known; its closest goal candidate missed by 0.027 mm, which suggests the legs fail on the last few µm into the
pad rather than on the direction, and the neck-down width is the other lever there. Not built: pad entry from the pad's edge rather than
its centre, legs of more than one bend after an exit, and a pair whose end leg starts uncoupled at the pad and couples after the
obstacle (the long-leg retry is the nearest form).

## 78. Pad-to-plane searches: the via term, `causes` with filled zones, measured (2026-11-13, D179)

The rest of M22 item 4 (§63). With `--plane-informed` the bound of a pad-to-plane search is the octile distance to the plane's box **plus
one via for a state on another layer than the plane's** (`router.cpp`, the search's `h`): such a search has no target cells but the plane
on its one layer, and every layer change costs at least `via_cost`, so the bound stays admissible and consistent. `tracemaker causes`
now fills copper zones that have no fill and routes its copies with soft zones, as `route` does (§54); `--no-fill-planes` keeps the old
reading.

Measured on the M22 gate set (33 `pcbench-bd-fail` boards, 10 M work, 8 variants, `bench/records/m22-plane`): `--plane-informed` gives
**byte-identical boards** to the base on all 33. No pad-to-plane search there reaches a point where the bound, the proof or the fallback
changes a decision, so item 4 does nothing for the gate. The option stays off. With it, all eight items of M22 are built and off; the best
arm (`--via-shove --escape-all`, §64) cut open connections by 3.5 % against the 15 % gate.


## 79. Power nets wide from the start (`--power-width`, 2026-11-13, D184, M23 E1)

`--widen-power` (§39.1) widens after routing where room is left; by then signals hold the channels a wide supply track needed. On
robomezzi the router left power at 0.25 mm where the designer drew 0.6 to 2.5 mm, and the closure loop's safety check passed only with the
designer's widths (`bench/records/closure`).

- **Which nets** (`src/app/route_job.cpp`, `supply_net_name`): the last hierarchy component is GND, VCC, VDD, VSS, VEE, VBUS, VIN, VBAT,
  VSYS, VMOT, VPP or PWR (an A/D/P prefix and an A/D/IO/Q suffix allowed, then `_`, `-`, `.`, `+`, a digit or nothing); a KiCad power
  symbol's `+NAME`; or a voltage (3V3, 5V, -12V, 1.8V). Stricter than `crules::power_like_name` (D25), which also takes sense lines
  (`/VInSense`) and KiCad's pin-derived names (`Net-(U4-…LOCAL_PWR…)`). Halves of coupled pairs are left out.
- **Target**: `--power-width MM`, unless `--widen-net` or a component rule's `width_for_current` states one (the largest stated counts).
  Every net whose target is wider than its class width is routed wide first (`RouterOptions::preferred_widths`).
- **Routing**: such a connection is first searched strictly at its target. A strict search cannot rip anything, so wide power never
  displaces a signal. If it fails, the connection is routed like any other at its class width, with the usual ladder (escapes, neck-down,
  negotiation). Trying it in the first pass only lost width and gained nothing (below).
- **Pad necks** (`passes::neck_at_pads`): a wide track ending in a narrower pad of its net is split, and the piece at the pad takes the pad's
  smaller side (never below the class width) for half the pad's larger side plus 0.2 mm. Only 0/45/90° tracks are split, so the split
  point lies exactly on the track and the result is copper the track already covered: no clearance can get worse.
- Then `--widen-power` (switched on by `--power-width`) tops up what was routed narrow where room is left.

**Measured** (`bench/records/m23-e1`): the power-wide set (`bench/sets/power-wide.txt`) is 30 PCBench boards drawn with seed 7 from the
314 under 800 kB whose designer drew at least half of the supply copper (≥ 100 mm) at 0.5 mm or wider (`bench/power_widths.py` on
`raw.kicad_pcb`). 3 M work, deterministic, KiCad-judged, `--power-width 0.5` against the base.

| | routed / connections | clean | supply copper at ≥ 0.5 mm: base / `--power-width 0.5` / designer |
|---|---|---|---|
| all 30 | 3,946 → 3,944 / 4,038 | 21 → 21 | **20 % / 94 % / 84 %** (of 12,354 / 12,644 / 14,186 mm) |

- No error added on any board, CPU −2.9 % at the same work. Of the 9 boards left open, two route more (ErgoDone +1, BTTF-TimeCircuits +2) and
  two fewer (SPEX_HAB −4, Unifying −1): −2 of 4,038.
- Wide attempts in the first pass only (an experiment, removed): the same routed counts on those 9 boards, width share 94 % → 91 %.
- **Off by default.** It changes every board with a supply net, and the gate of doc 18 §20.2 asks for equal completion; −2 is close to
  that and not equal. It is the setting the KiCad plugin should offer (E2).


## 80. Octilinear doglegs (`--octilinear`, 2026-11-13, D187, M23 E3)

The router's paths leave the lattice through any-angle smoothing (§10), so a finished board carries tracks at odd angles: on tiers A-B one new
segment in seven (3,659 of 24,433). A designer reads them as unfinished, and a hand edit has to break each one.

- **What it does** (`src/passes/octilinear.{hpp,cpp}`): every new, unlocked track more than 0.1° from an axis and from a diagonal
  (`off_octilinear_segment`, integer arithmetic) is replaced by a dogleg of two tracks on the eight directions. There are two candidates, the
  diagonal leg first (`a + d`) or the straight leg first (`b − d`); the first that passes is taken. Ends do not move, so connectivity, the
  pads reached and the nets are unchanged.
- **The check**: both legs must be free in the router's obstacle model (`Obstacles::segment_state`), against the board and all new copper,
  including the doglegs already made, which update the model at once. This is the exact check used to commit a route (rule 1).
- **Not made**: a leg shorter than `--octilinear-min-leg` track widths (default 0.5; a leg that short would be a jog of its own), and a
  corner that turns acute with copper of the same net, layer and point (the neighbour's direction is taken from its own new legs if it was
  replaced). Locked tracks are never touched (rule 6).
- **Budget**: `--pass-work` exact checks; when they run out the remaining tracks stay as they are (rule 5).
- **Where**: the first after-route pass (§39), after the pad necks of `--power-width` and before widening, judged like every after-route pass: kept only if no net has
  more unconnected items after it (`no_worse`). The summary has `octilinear` (off-angle, replaced, no room, short leg, acute, checks).

**Measured** (`bench/records/m23-e3`): tiers A and B, 40 boards each, 3 M work, deterministic. Off-angle segments are counted on the boards as
written (`bench/octilinear_count.py`, the engine's test).

| | routed | clean | DRC errors added | off-angle segments | shorter than their width |
|---|---|---|---|---|---|
| none | 7,740 / 8,017 | 64 | 0 | 3,659 | 1,777 |
| min leg 1 width | 7,740 / 8,017 | 64 | 0 | 2,826 (−23 %) | 1,778 |
| min leg 0.5 width (default) | 7,740 / 8,017 | 64 | 0 | **2,245 (−39 %)** | 2,492 |

Tier A alone −56 %, tier B −34 %, wall time the same. The gate of doc 18 §20.2 (a third fewer, no loss, no error added) is met with the half-width
minimum, at the price of 712 more segments shorter than their width. **Off by default in the engine** (it changes the copper of every
board) and **on in the KiCad plugin** (`"octilinear": true`, kicad_plugin/README.md). The rest are tracks where neither dogleg fits, mostly
between the pins of fine-pitch parts.

## 81. Return-path audit in every run report (2026-11-13, D188, M23 E4)

The reference-return audit (§42) analysed only nets the user named, and the critical-net rules (§44) only ran when asked. So a default run
said nothing about whether a USB pair or a crystal line had copper under it.

- **Default**: on a board with a zone of a net and more than one copper layer, and with none of the critical-net options given
  (`--critical-auto`, `--critical-nets`, `--critical-first`, `--critical-via-cost`, `--critical-via-max`, `--split-cost`, `--split-hard`,
  `--si-rules`), the nets `--critical-auto` would find (component roles: clocks, crystals, RF, USB, Ethernet, PCIe, DDR, ...; and named
  differential pairs) are found and audited after the route on the refilled board. `--no-critical-audit` turns it off.
- **Report only**: the nets are not passed to the router (no order, no via cost, no split cost), so the copper is the run's without it:
  StickHub routed with and without it writes byte-identical boards.
- **Summary and report**: `critical_nets` as in §44, with `"mode": "audit"`. The run report's audit section says how the nets were
  found, and flags the board (a warning box) only for a return-path fault: a split crossed, a layer change with no return via or
  capacitor within reach, or a detour over the listed threshold (2 mm). Open connections are not counted, since the Result section has them.
  A board with no such net says that the nets were looked for and none was found.

**Measured** (`bench/records/m23-e4`): the 8 planes boards, one run each. 4 have critical nets (RoyalBlue54L-Feather 6, StickHub 18,
interf_u 2, plane_smd 2): StickHub is flagged on 4 nets and interf_u on 1, while RoyalBlue and plane_smd get "no return-path fault". The other 4
have no clock, pair or high-speed role and say so. The audit took no measurable time (StickHub 40 s with it, 44 s without; noise on a shared
machine).

## 82. One time limit for the whole run (`--time-total`, 2026-11-13, D186, M23 E6)

`--time T` limits each stage: the plain run, each relax rescue pass (D160, D163), each advisor round and each repair. A board left open
therefore took about three times T (the plugin at `--time 60`: 325 s, `bench/records/m23-e2`).

- **`--time-total T`** (`src/app/route_job.cpp`): one deadline from the job's start. If the relax rescue may follow, the plain run gets
  `--rescue-share` of T (default 0.75), otherwise all of it. Each rescue pass gets what is left divided by the passes still to run. The advisor
  round, the repair windows, the refill repair and the thermal repair each get at most what is left. A stage with less than 1 s left is
  skipped, and the log says so. `--time` keeps its meaning when `--time-total` is not given.
- The summary records `time_total_s`, and the live page's budget line shows the total and the plain run's share.
- **The KiCad plugin's default is `--time-total 120`** (it was `--time 120`).

**Measured** (`bench/records/m23-e6`): the 33 failing tier B-D boards, three arms at once on a loaded machine.

| | routed / 16,935 | wall, median / max s |
|---|---|---|
| `--time 40` (each stage 40 s) | 15,871 | 136 / 168 |
| `--time-total 120`, share 0.5 | 15,909 | 126 / 144 |
| `--time-total 120`, share 0.75 | **15,982** | 124 / 148 |

At the same wall time, share 0.75 routes 111 more connections than the per-stage limit: a longer plain run is worth more than the rescue
passes on these boards. **Limit**: the total is a target, not a hard stop. Stages stop at their own check points, and the relax pass's
legalising stage does not stop on the time limit: 14 of 33 boards took more than 125 s, the most 148 s (P8000_WDC_Emulator, whose 30 s rescue
took 45 s). Most of that was the load: on a quiet machine (`bench/records/m23-e5`, `e5t-new`, `e5c-new`) the same 33 boards end at a median of
123 s and at most 134 s, 5 or 6 of them over 125 s, and P8000 at 124 s.

## 83. Throughput: CPU fields skip the rows that cannot change (2026-11-13, D189, M23 E5)

**Is completion limited by search?** On the 33 failing tier B-D boards (`pcbench-bd-fail`, no rescue), 40 M work routes 16,034 of 16,935
connections against 15,409 at 5 M: open −41 %, better on 26 boards and worse on none. That is about +210 connections per doubling of the work.
A few boards are not limited by it: DronPi routes 341 of 352 whether its best variant does 6 M or 87 M expansions.

**Where the time goes** (gprof, DronPi, one variant and thread, CPU fields; built with clones off, `-fno-ipa-sra -fno-ipa-cp
-fno-partial-inlining`, since gprof otherwise charges a clone to the symbol before it). Fields 22 %, the search loop 13 %, the open list's heap 9 %,
routed-copper checks 7 %, fixed-copper codes 6 %. The heap's share is mostly gprof's per-call cost: a 4-ary heap, which pops in the same
order, gained 0.5 % of wall time and was not kept.

**The change** (`src/gpu/field_cpu.cpp`, `field_cpu`). The field is a fixpoint of line sweeps in eight directions plus a via step, repeated until
a round changes nothing (§5.2). After the first rounds the changes are local, near obstacles, yet every round swept every row. Now a row
is skipped when the step cannot change it:

- along a row, when the row has not changed since the same sweep (layer, direction) last processed it;
- across rows, when the row it is relaxed from has not changed since then (values only fall, so the row stays within its predecessor's
  values plus the cost);
- in the via step, when no layer of the row has changed.

A tick per (layer, row) records the last change, and a tick per (layer, direction, row) the last time it was processed. Every skipped step
is one that would have changed nothing, so the field, each sweep's change flag and the round count are those of the line-by-line
reference: `field_cpu_reference`, compared in `tests/test_gpu.cpp`. The GPU kernel is unchanged.

**Measured** (`bench/records/m23-e5`; every output byte-identical, the quick tier's 30 boards too):

| | before | after |
|---|---|---|
| CPU field, ns per cell (DronPi / Aleste / mini_mass) | 79 / 63 / 53 | 41 / 39 / 25 |
| one variant, one thread, `--no-gpu`, 10 M work, wall s (same boards) | 16.20 / 18.71 / 39.39 | 14.81 / 18.11 / 28.64 |
| eight variants, 8 threads, GPU available, 20 M work, wall s (Aleste / mini_mass) | 36.34 / 61.07 | 33.13 / 58.83 |

Fields under 500 k cells still go to the CPU (D158): with every field on the CPU, mini_mass took 80 s. **At equal wall time**
(`--time-total 120`, the 33 boards) the difference is not measurable: +13 connections with the GPU, −18 with `--no-gpu`, both within the
noise of time-limited runs. The work curve above predicts about +15 to +20 for a speed-up of this size. The doc 18 gate is not met; the
speed-up is kept because it is exact and makes every run faster.

## 84. The warm start is the ramp's floor (2026-11-17, D191, M26 F8)

**Problem.** A clearance ramp (§41.2, and `--relax`, which turns one on) starts under lowered clearances, so the board a warm start brings
(`--warm-pcb`, `--state-in`) was never scored under the board's own rules. `best_final` only held states reached under the board's rules
after the ramp, and the run could return a board with fewer routes than it was given, against rule 4. On srj20 sample040, warm from a board
with 2 open, a ramp that ran out of rounds while relaxed (`--ramp-from 0.01 --rounds 2`) returned 16 open.

**Change.** Before the first round, the first variant scores the warm start under the board's rules with no search (work 1, no time: the
same round that legalises a run ending relaxed). The run returns that result if nothing it finds routes more. It is only a floor: the
stages and the breathing still start from what the ramp finds. The relax rescue (§68) already keeps the better of its start and its
result, so it turns the floor off (`RouterOptions::warm_floor`), and a run without a warm start is unchanged.

**Measured** (`bench/records/m26`). On the same sample040 run, the old binary returned 16 open and the new one 2: the warm start's count,
judged by KiCad with no added error. The scoring round moves some of the copper (370 of 1,243 segments and 111 of 356 vias differ from the warm
board) but routes the same connections. A test (`tests/test_txn.cpp`) warm-starts a ramp from a complete 24-connection board, which
without the floor returned 17 routed. The default route is unchanged: the floor applies only to explicit warm starts with a ramp.

## 85. Connection order by crossings, in every variant (2026-11-17, D191, M26 F7)

**Problem.** A designer routes the long connections that cross the board first. The breakout portfolio (D101) draws each variant's order
from shortest first, deep package pins first and jittered. `--order` reaches variant 0 only, so no run could put the long, crossing
connections first in every variant.

**Change.** `--order 4` sorts the connections by how many other connections' straight pad-to-pad lines cross their own (most first),
then longest first. Lines that share a pad do not cross, and a connection to a zone has no line. `--order-all N` gives every variant
order N. Both are off by default. A test checks that with `--order-all 4` the routes come back in descending crossing count.

**Measured** (`bench/records/m26`, F7). From nothing on srj20 152, 070 and 040 (3300 s, 16 variants), the control left 7, 7 and 6 open.
Crossings first left 10, 8 and 13; longest first 12, 7 and 12. One order in every variant loses the portfolio's diversity, and the
connections that had room in the short-first order fail instead. Not adopted.

## 86. Lanes under a ball-grid package (2026-11-17, D191, M26 F6)

**Problem.** On the srj20 boards that never finish, most open connections cross under the BGA to the opposite side. The best boards weave
those tracks between the vias inside the package, closing the channels the inner balls need. A designer runs them straight along the ball
rows and columns on the far layer, between the rows of dog-bone vias.

**Change.** `--package-lanes PEN` (pitches per lattice step). Inside a ball-grid package (the boxes of doc 16 F3) and on a layer other than
its pad layer, a track cell more than a quarter ball pitch from every ball row and column line costs PEN extra. This applies only to
connections at least `--package-lanes-mm` long (8 mm), so the dog-bone escapes are unaffected. It is a cost, never a block. A penalty,
not a bonus, keeps the search's lower bounds valid. It is off by default.

**Measured.** See doc 18 §21 (F6).

## 87. Crossings per connection in the summary, and a layer hint (2026-11-17, D191, M26 F9)

Every route writes `line_crossings` to the summary: pairs of connections whose straight pad-to-pad lines cross, counted once when the
connections are planned (`line_crossings` in `router.cpp`, also used by `--order 4`). On a two-layer board with connections open through
congestion and at least 11.5 crossings per connection (`kTwoLayerCrossings`), the "next" advice adds a line suggesting `--try-layers 2,4`.
The threshold comes from the router's count on all 200 srj20 boards. The eight boards above it (11.8-14.6) were never routed clean on two
layers. The highest board that has been routed clean is at 11.0 (`bench/records/m26/f9`). The routing is unchanged.
