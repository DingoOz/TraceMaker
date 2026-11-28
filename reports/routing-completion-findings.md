# TraceMaker Routing Completion Audit

Audit of TraceMaker's routing engine (`src/route/router.cpp`, `src/route/router.hpp`, `src/route/obstacles.cpp`, `src/route/obstacles.hpp`) focused on concrete bugs and structural bottlenecks that prevent reaching 100% routed traces.

## How TraceMaker Routes Today

TraceMaker runs a portfolio of up to 8 (or up to 64 seeded) variants of a 3D octilinear lattice A\* detailed router with lazy exact KiCad-parity DRC checks:

1. **Connection planning (`plan`, `src/route/router.cpp:548`)**: Computes a static Prim MST of two-pin pad-to-pad (or pad-to-zone) connections per net over initial copper clusters.
2. **Search (`search`, `src/route/router.cpp:1396`)**: Runs A\* over `(layer, gx, gy, incoming_dir)` on a fine lattice (`pitch ≈ (width + clearance) / 6`, 25–100 µm) with a GPU/CPU multi-layer cost-to-go field heuristic on large windows and an optional flood-fill reachability pre-check (`reach_check`).
3. **Commit (`commit`, `src/route/router.cpp:1803`)**: Merges collinear lattice runs, attaches pad legs/escapes, checks every segment and via against exact DRC rules (`Obstacles`), commits copper, and in negotiated mode rips conflicting victims and bumps PathFinder `history`.
4. **Negotiation & Restarts (`run`, `src/route/router.cpp:5364`)**: Pass 0 runs strictly (`strict_pass = true`); passes 1–39 allow crossing routed copper (`soft = true`) with rip-up and reroute. When passes end or stall, the router restarts hardest-first while preserving `history` and `nogoods`.

---

## Concrete Bugs Directly Blocking 100% Completion

### 1. Unrippable copper is treated as cheaply crossable during A\*, causing repeated commit rejections

* **Location**: `src/route/router.cpp:890`, `978`, `1945-1976`; `src/route/obstacles.cpp:977-1099`, `405-523`, `600-649`
* **Cause**: In negotiated (`soft = true`) searches, `Obstacles::routed_state()`, `routed_via_state()`, `copper_state()`, `holes_edges_state()`, `physical_copper_state()`, `physical_hole_state()`, and `coupling_state()` treat **every** routed item (`it.owner >= 0`) as rippable (returning state `1`, crossable at `soft_unit = 1 mm`). Only inside `commit()` (`router.cpp:1945-1976`) does the router reject paths whose victims include:
  * `--first-nets` connections (when the routing net is not itself in `--first-nets`),
  * bus connections (when the routing net is not a bus net),
  * bundle escape / tunnel lanes (`bundle_lane`),
  * connections protected by an active transaction (`txn_protect`), or
  * connections that have hit the per-connection rip cap (`cs[v].rips >= rip_cap`).
* **Impact**: When `commit()` rejects the path, it returns `false` **before** `bump_history()` (`router.cpp:1978`) and without calling `learn_block()`. A\* therefore has no penalty or block for that copper: on the next larger window attempt (`search_and_commit_dir`), it finds the exact same illegal crossing again (crossing at `1 mm` is cheaper than a `3 mm` via or detour), fails every `soft_attempts` window, and records a nogood — even when a completely legal detour or layer hop around the unrippable trace exists. This directly causes late negotiation stalls with `"would rip a connection already ripped too often"`, `"would rip a --first-nets connection"`, `"would rip a bus connection"`, `"would rip a bundle lane"`, and `"would rip a connection of the running transaction"`.
* **Fix**: Pass an unrippable-owner check (e.g., `const std::vector<std::uint8_t>*` or callback/mask per search) into `Obstacles`, so that when `soft == true`, any routed copper/hole belonging to an unrippable owner returns state `2` (blocked) during A\* search and endpoint/escape checks instead of state `1` (rippable).

---

### 2. `nogoods` hash collisions silently skip valid escalation rungs, adjacent connections, and wider windows

* **Location**: `src/route/router.cpp:2354-2359`, `2399`, `2474`, `5792-5802`, `2191-2192`
* **Cause**: The nogood key `ng` hashes `(window_signature(wb) ^ (current << 3) ^ (soft_mode ? 1 : 0) ^ (force_escapes ? 2 : 0) ^ (via_retry_on ? 8 : 0) ^ (width_override << 20) ^ (has_guide ? 4 : 0))`. Multiple bugs cause false nogood skips:
  * **Bit-overlap collision between `via_retry_on` and `current`**: `via_retry_on` uses `8u` (`1 << 3`), which directly overlaps the low bit of `current << 3`! Whenever an even connection `2k` fails `via_retry` (`(2k << 3) ^ 8 == (2k + 1) << 3`), its nogood key is **identical** to odd connection `2k + 1`'s normal search whenever `window_signature(wb)` has the same routed item IDs (e.g., empty in pass 0 or shared neighborhood), causing connection `2k + 1` to be skipped without ever running a single search!
  * **`via_override` is missing**: When `force_escapes = true` fails (`router.cpp:5794`), `ng` is recorded with `width_override = 0`. Immediately afterward (`router.cpp:5795-5798`), the neck-down rung sets `width_override = neck_width(net); via_override = true;` and calls `search_and_commit(st.c, false)`. Whenever `neck_width(net) == 0` (the class track width already equals the board minimum or is `<= 0.15 mm`), `width_override` remains `0` — producing the **exact same `ng`** and skipping the neck-down via search as a nogood without ever running it.
  * **`strict_pass` with `rip_up = false`**: Pass 0 (`strict_pass = true`) tries only 2 windows (2 mm and 6 mm; `router.cpp:2474`) with the comment *"anything harder is left to negotiation"*, and records `ng` on `"no path in window"`. When `rip_up == true`, skipping the 4-window strict search in pass 1 when `wb` is unchanged is actually beneficial (forcing pass 1 to try 20 mm / whole-board strict windows before negotiation added +800k flood cells on `uC3Moy_uC3Moy` at 1M work and cost 1 connection: `41 → 40/41`). However, when `rip_up == false`, there is no negotiation to leave it to, so setting `strict_pass = true` capped pass 0 at 2 windows and poisoned `nogoods` for pass 1.
  * **`expansion_cap` / `txn_protect` / `rip_cap` / `unrippable` mask / `out_of_budget()`**: Failures inside `txn_try` / `tune_with_room` (with a small `expansion_cap`) or when `out_of_budget()` fires still write into `nogoods` (`router.cpp:2399`), poisoning later unconstrained searches. Also, `last_miss` was not cleared on a nogood hit, leaking the previous connection's `Miss` state into the escalation check.
* **Fix**: Use disjoint bit positions (`flags` in bits `0..5`, `current << 8`), include `via_override` and `bus_mode`, gate `strict_pass` on `opt.rip_up`, clear `last_miss` on nogood hits, and never insert into `nogoods` when `out_of_budget()` or when a caller `expansion_cap > 0` fails without proving enclosure.

---

### 3. Asymmetric "tight" (`margin = 0`) fallback on routed copper, plus unnecessary `+0.71 * pitch` margin on vias

* **Location**: `src/route/router.cpp:869-892`, `958-979`, `1698`, `5831`
* **Routed copper bloat**: In `point_state()`, on the cached fast path (`use_cache == true`), fixed copper falls back from `hw + margin` (`0.71 * pitch`) to `hw + 0` (`st = 3`, "tight"). Against **routed copper** (`router.cpp:889-891`), when fixed copper is free (`st == 0`), it only probes `hw + margin` and immediately returns `2` (blocked) without retrying `margin = 0` — unlike the `!use_cache` branch right above it (`router.cpp:869-871`). In strict mode, this adds a phantom `+0.71 * pitch` keep-out around every routed trace and via (wasting ~12–33% of channel density); in soft mode, it falsely treats legal adjacent tracks as crossings (charging `soft_unit + 4 * history`).
* **Via bloat and false `st.dead` verdicts**: `via_cost_at()` (`router.cpp:958`) and blind/micro via checks (`router.cpp:1698`) inflate both via diameter and drill by `margin = 0.71 * pitch` with **no `margin = 0` fallback**, even though vias are placed at exact lattice points and do not sweep between cells. On a 50–200 µm lattice, this inflates effective via diameter by +71 µm to +284 µm, blocking tight BGA/QFN via sites and causing negotiated searches to falsely prove `Miss::Enclosed` and mark genuinely routable connections `st.dead = true` (`router.cpp:5831`), permanently dropping them for the rest of the run.
* **Fix**: Add the `margin = 0` tight fallback for routed copper in `point_state()` (matching `!use_cache`), and remove the `0.71 * pitch` margin from `via_cost_at()` / blind-micro via checks (or fall back to `margin = 0` at a small tie-break cost).

---

### 4. Unconditional `via_retry` drains strict-pass budget before negotiation begins

* **Location**: `src/route/router.hpp:61`, `src/route/router.cpp:2250-2274`, `5806-5809`, `5853`
* **Cause**: `opt.via_retry` is enabled by default (`true`) and runs after **every** failed strict search — including `Miss::Enclosed` (proved unreachable at any via cost) and `Miss::Window` (same window, so changing prices cannot create a path). In pass 0, `cs[ci].fails` is not incremented until `router.cpp:5853`, so `reach_check == 1` does not run on attempt 0 of `via_retry`, letting it run a full A\* (up to 3M expansions) + reverse probe on an already-proved enclosure.
* **Impact**: Pass 0 burns the time/work budget before pass 1 (negotiation / rip-up) ever runs a single expansion.
* **Fix**: Gate `via_retry` on `last_miss == Miss::Budget` (the only failure mode where cheaper vias can help A\* find a path before hitting the expansion cap).

---

### 5. Compounding minor bugs

* **Cumulative `res.rips` in pass-stall break** (`src/route/router.cpp:5898`): `if (pass > 0 && res.routed <= routed_before && res.rips == 0 && txn_attempts_pass == 0) break;` checks cumulative `res.rips` across the entire run rather than rips during the current pass. Once any rip occurs in pass 1, stagnant passes never exit early to trigger a restart unless `stall_passes > 0` (default `0`).
* **Over-broad permanent `learned_block`** (`src/route/router.cpp:2069-2076`): When a merged segment fails an exact check without any single sampled disk failing (e.g., one diagonal step clipping a pad corner), the fallback loop permanently inserts **every** interior lattice point along the entire merged segment into `learned_block` and never clears it on restarts.
* **Single cached escape per direction** (`src/route/router.cpp:760-773`): `escapes()` breaks at the first fixed-free lattice point `k` along each of the 8 rays. If routed copper later occupies that single point, `add_escapes()` discards that entire direction even if `k+1` is open.

---

## Structural / Algorithmic Bottlenecks

1. **Static pad-to-pad MST with no T-junctions onto existing same-net copper** (`src/route/router.cpp:548-664`, `1425-1462`, `2773-2796`):
   `search()` only targets `pad_b` (or `zone_b`), never already-routed tracks, vias, or other pads of `c.net`. Multi-pin nets (power/GND without planes, clocks, buses) cannot tap into a nearby same-net trace or dynamically re-parent away from a congested target pad, and `joined()` checks only the static connection graph rather than actual copper connectivity.
2. **Blind pad-to-plane (`zone_target`) searches** (`src/route/router.cpp:1486`, `1568`, `1587`):
   `zone_target` searches run with `h = 0`, no cost-to-go field, and no reachability pre-check, flooding up to the 3M expansion cap when blocked or non-trivial.
3. **No local multi-net rip-up by default**:
   On non-breakout boards, `txn = 0`, `lns_open_trials = 0`, and `polish_fraction = 0`. When a pin is boxed in by neighbors' routed tracks/vias, sequential single-net rip-up struggles without proof-triggered neighborhood rip-up and an end-game retry pass (see also `reports/Layer aware routing and via placement.md`).

---

## Recommended Fix Order

1. **Make unrippable routed copper blocked (`2`) during A\* search** (highest leverage; directly removes wasted search & commit-reject loops on rip-capped, `--first-nets`, bus, bundle, and transaction-protected copper).
2. **Fix `nogoods` key and insertion guards** (include `via_override`, `strict_pass`, skip poisoning on `expansion_cap` / `txn_protect` / `out_of_budget()`).
3. **Fix routed-copper tight fallback in `point_state()` and via `margin` in `via_cost_at()`** (recovers 12–33% channel packing density and eliminates false `st.dead` / blocked tight vias).
4. **Gate `via_retry` on `last_miss == Miss::Budget`** (stops pass 0 budget drain before negotiation).
5. **Fix pass-level rip counter in stall break (`router.cpp:5898`), narrow `learned_block` to the failing step, and add multi-pin same-net copper targeting / proof-triggered local rip-up**.
