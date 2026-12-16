---
status: plan
code: []
---

# 18 — Candidate features for the roadmap (research and plan)

> Part of the TraceMaker plan. Start at [`../PLAN.md`](../PLAN.md). Written 2026-10-14 after M16, issues #4–#8 and #24 were closed.
> **Update (2026-10-16): M17 was built and measured (docs/10 §11, D121, D122, `bench/records/m17`). Two statements below are corrected by it: PCBWorld's "679 real boards" (§2, §3, A1) are derived from PCBench, so A1 is
> not an independent second corpus; and the paper was read in full (§1). The rest of this note is as written on 2026-10-14.**
> **Update (2026-10-24): D3, the run report, was built (§9, D136).**
> **Update (2026-10-27): C3, pours and the layer-count advisor, was built (§10, D138).**
> **Update (2026-11-08): A3, the Kookabus boards, is a private fixture set (§19, D176); §7's open question is answered.**
> **Update (2026-11-13): group E, features for a finished and usable KiCad board, researched after M16-M22 (§20, D183).**
> **Update (2026-11-17): group F, a reserved BGA fanout for the srj20 boards that never finish, from looking at where they stay open (§21, D191, M26).**
> **Status (2026-10-15): adopted as the roadmap's M17–M21 on the owner's answers in §7 (decision D118). Nothing here is built.** The
> candidates keep the numbers they have in §4; §5 is the order that the answers gave. This note changes no code. Evidence tags: **[R]** checked in this repository (file or doc named), **[W]** from a web source (vendor
> claims are marked as self-reported), **[A]** my estimate or assumption.

## 1. How this was made, and what it cannot tell you

Read: the roadmap, the open ("not built", "still open", "next") passages of docs 04–17, the non-goals of doc 01, the morning reports, the
release page, and the current repository for each gap named below. Searched the web (US-only search tool, standard mode) for KiCad 10's
release notes, tuning profiles in KiCad's source documentation, the KiCad IPC API, the commercial AI layout tools, pin swapping, and 2026
papers on learned PCB routing.

Limits, so the ranking is read with them in mind:

- **No user research.** Nothing here comes from asking people what they need. The ranking follows evidence in the repository and the field,
  and two guesses about the audience (§7).
- **Vendor material is self-reported.** Quilter, DeepPCB and Flux publish comparisons of themselves; I found no independent validation [W]
  and quote no vendor number.
- **PCBWorld's paper was not read in full** when this note was written (only the abstract page); it was read in full on 2026-10-16 for M17, and its D3 set is derived from PCBench (docs/10 §11.1).
- **Nothing was run for this note** except reading. No candidate has a measurement of its own gain yet; each carries the experiment that
  would give one.

## 2. Where TraceMaker stands (facts to plan from)

| Fact | Source |
|---|---|
| Clean pass (KiCad judge, 8 variants, 120 s) A 100 % (40/40), B 70.0 % (28/40), C 63.3 % (19/30), D 54.5 % (12/22); Freerouting 2.5: 100 / 50 / 46.7 / 36.4 %. No board has an error added by routing | [R] `dev/morning-report-2026-10-07.md` |
| M8 gate (from-scratch clean pass 90 % on held-out set S) is at 85 %; M9 gate (dense-package boards) is at 41 %; M7's SA-PCB comparison was never measured | [R] memory note `tracemaker-plan`, morning report |
| What fails is fan-out at a package; PCBench boards are judged under KiCad's default rules, which their own human layouts mostly fail (6 of 92 pass) | [R] doc 05 §16–§20, doc 04 §10 |
| BGA breakout boards: srj19 about 95 %, srj20 78 % (160/200 with up to 433 s) against tscircuit's 92 % / 79 % | [R] README, doc 16 §10 |
| PCBench has no stackups, so impedance classes (doc 15 §15) and the plane-split features (doc 05 §42, §44) cannot be measured on the quick tier; the #24 measurement used four plane boards, one seed | [R] doc 15, `bench/records/issue24/README.md` |
| The router has one width per net; per-layer widths are not built | [R] doc 15 §15 (line 1642) |
| No pin or gate swapping; non-goal of version 1, "later, opt-in, with back-annotation" | [R] doc 01 §4 |
| `--relax` completes srj20 boards no ordering or reservation helped; I found no measurement of it on PCBench tiers B–D (searched docs 05 and 10) | [R] doc 17 §9, doc 05 §41.3 |
| PCBWorld (679 real boards, its published baselines in doc 10 §3) has a fetch script entry but was never fetched or run: `bench/data` has no `pcbworld` | [R] `scripts/fetch_fixtures.sh`, `ls bench/data`, doc 10 |
| Release v0.9.0 has one asset, the promo video. There is no binary and no plugin archive to download; building needs GCC 15 (and CUDA 12.x for the GPU) | [R] `gh release view v0.9.0` |
| The KiCad plugin was driven in a running KiCad 10.0.6 GUI (Xvfb, one undo step); not checked: that KiCad builds the plugin's virtual environment and shows its button | [R] doc 08, morning report 2026-10-07 |
| A long-running `tracemakerd` is not built; each plugin run starts the engine afresh | [R] doc 08 |
| Viewer: control channel (pause, step, seek), minimap, WebGPU backend, TLS not built | [R] doc 09 |
| Set-up takes 135 s on LeeChee (obstacle queries); GPU DRC broad-phase and GPU global routing not built, measured not to pay | [R] doc 05 §19, D55, D56 |
| #24's three options are off by default; `--si-rules` is not the best measured combination, and the effect was measured with one seed on four boards, where run-to-run noise is as large as some differences | [R] `dev/morning-report-2026-10-15.md` |

## 3. What the field is doing

- **KiCad 10 (released 2026-03-20)** [W: kicad.org release post; KiCad source documentation]. Track tuning was rebuilt: time-domain
  constraints (delay, not only length), **tuning profiles** with per-layer track width and differential gap, per-layer propagation delay, via
  delay overrides, a target impedance computed from the stackup, assigned to net classes; a graphical custom-rule editor; **PCB design
  blocks** (reusable layout modules); **pin and gate swap** with forward and back annotation (unconstrained; a constrained system "may come
  in future versions"); jumpers (same net, no ratsnest); inner-layer footprint graphics and keep-outs; suggested fixes for DRC errors; importers
  for Allegro and PADS. A `.kicad_pro` already has a `tuning_profiles` block (empty in the KiCad demos in `bench/data`) and the rule severities
  `missing_tuning_profile` and `tuning_profile_track_geometries` [R]; the engine reads neither [R: no match in `src/`].
- **KiCad IPC API** [W]: in KiCad 9 and 10 it talks to a running GUI only; headless use, plotting and export arrive with KiCad 11; KiCad 11
  stops bundling Python, so plugins move to their own interpreter. Third-party reports of editing a board through `create_items` and
  `push_commit` match what the plugin does [R].
- **Commercial AI layout** [W, self-reported]: Quilter targets complex DDR / PCIe / RF boards and returns several candidate layouts with a
  scorecard; DeepPCB presents learned global routing; Flux's auto-layout runs after the engineer has routed differential pairs, impedance-
  controlled lines and high-speed interfaces by hand. Common ground in how they sell: critical interfaces are where trust is lost, and
  buyers ask whether they can see why the tool did what it did and audit constraints and violations quickly.
- **Research** [W: abstract only]: PCBWorld (July 2026; open environment on KiCad, 679 real boards, eight engine-checked metrics) reports
  that tool-using agents beat grid-action RL and open-loop LLMs, that an RL policy trained on synthetic boards approaches rule-based routers
  on real ones, and that learning-based methods are not yet competitive with rule-based routers. OmniRouting (August 2026) is a benchmark
  for LLMs and multimodal models on routing.
- **Pin swapping** [W: Altium, Siemens, Cadence material]: described as a way to cut crossovers and layers, needs an up-front definition of
  which pins may swap, and must be passed back to the schematic. I found **no independent measurement** of the gain, and one trade article
  warns that a swap that looks harmless can break FPGA timing.

What this says for TraceMaker: its differentiators (determinism, exact checks, transactions, KiCad as judge, the stuck report, the audit
reports) fit "auditable". The field's open ground is high-speed interfaces done *with proof*; KiCad 10 just made the data for that
(per-layer geometry and delay) a native project setting that TraceMaker does not yet read.

## 4. Candidates

Effort: **S** one session, **M** two to three, **L** four or more [A]. Every candidate keeps the project rules (determinism, exact check,
a reference path for every accelerated path, off by default until measured, results in `bench/records/`).

### Group A — Measure on the field's data, and be installable

| # | Candidate | Why (evidence) | Effort | Gate |
|---|---|---|---|---|
| A1 | **PCBWorld-Bench run.** Fetch the set, route all 679 boards in the standard configuration, classify failures, compare with its published baselines (read the paper first) | The newest public benchmark of real KiCad boards; never run [R]; PCBench's weakness (default-rule judge, no stackups) makes a second, independent set worth having | S | A report with clean pass and completion per board class beside the published baselines, failure classes counted, and the boards TraceMaker loses to a baseline listed. No "better than" claim until the baselines' own settings are matched |
| A2 | **Prebuilt releases.** CI builds a CPU-only Linux x86_64 tarball and the KiCad plugin archive (PCM format) on a tag and attaches both; macOS arm64 if the CI runner allows | Release v0.9.0 has no binary [R]; GCC 15 is a high bar for the people the plugin is for | S–M | On a machine with no compiler: download, install the plugin archive, route `plane_smd` in under five minutes; a CI job does the same on a clean container |
| A3 | **A modern-boards set** with stackups and real interfaces (USB, DDR, PCIe, RF), 10 to 30 open-hardware boards with licences that allow storing them or a fetch script that pins commits | The SI features (D114–D117, impedance classes) are unmeasurable on PCBench [R]; repository boards (StickHub, CM5 Minima, a Jetson carrier) are few | M | Set committed as a manifest; every SI option run on it with the quick-tier rules (options off byte-identical) |
| A4 | **Version-drift watch.** A scheduled job runs the DRC parity corpus and the round-trip test against the newest `kicad/kicad` container, and against the KiCad 11 nightly when one exists | KiCad changes rule semantics between point releases (D80 followed 10.0.3) and 11 changes the plugin runtime [W] | S | A failing parity run opens an issue with the first divergent board |
| A5 | **Settle #24 with data.** Five seeds, twelve plane boards; choose the defaults of `--si-rules` from the result (the best measured combination is not what `--si-rules` is today) | The effect was measured with one seed and noise matches some differences [R] | S | A table with spread per option; `--si-rules` equals the combination that wins, or the doc says why not |

### Group B — High-speed done with proof (builds on D114–D117 and KiCad 10)

| # | Candidate | Why | Effort | Gate |
|---|---|---|---|---|
| B1 | **Read KiCad 10 tuning profiles.** Parse `tuning_profiles` and the net-class assignment; give the router **per-layer track width and pair gap** (microstrip on the outer layers, stripline inside), use KiCad's via and per-layer delays in the skew and length rules instead of the engine's own table (`src/crules/impedance_rules.hpp`), and match KiCad's `tuning_profile_track_geometries` rule in the DRC | Closes a gap the docs already name (one width per net) [R] and a KiCad 10 setting the engine ignores [R]. Format must be taken from a populated KiCad 10 project: the demos' list is empty | M | Boards with profiles route with each layer's profile width; `kicad-cli` with `tuning_profile_track_geometries` enabled adds 0 errors; DRC parity corpus extended with profile boards; options off byte-identical |
| B2 | **Time-domain matching.** Length and skew groups in picoseconds with per-layer and via delays (B1's data), meander tuning to a target delay, a check against KiCad's own length / skew rules | KiCad 10 headline feature [W]; DDR byte lanes and pairs are where the commercial tools aim [W]; the DRC already reads `ps` as a unit [R: `rule_engine.cpp`] | M | A DDR-style generated fixture and two real boards within tolerance by KiCad's DRC, in delay, not only length |
| B3 | **Close the audit loop.** Run the return-path stitching pass (`--stitch-vias return`) inside `--si-rules`, re-audit, and report unstitched layer changes and remaining detours as warnings with the net and the place | The audit (§42) and the stitch pass (§39.3) exist but are two commands; the issue's "hooks left" were exactly this [R]. Needs a reference plane net on two layers | S–M | On the four plane boards (and A3), unstitched layer changes of critical nets fall, 0 added DRC errors, quick/mid/planes unchanged with options off |
| B4 | **Parallel-run limits** (a geometric 3W / parallel-length proxy, report and cost, no simulation) | Crosstalk is the next thing after splits and vias on JLCPCB's list in spirit; but **no evidence of demand** in the repository, and doc 01 excludes simulation | M | Do not start without A3's boards showing parallel runs that matter. Listed so the question is asked |

### Group C — Routing and placement capability

| # | Candidate | Why | Effort | Gate |
|---|---|---|---|---|
| C1 | **`--relax` and `--txn` on PCBench B–D failures.** Run the failing boards of tiers B, C, D with `--relax` (and transactions), count the boards that complete | `--relax` finished srj20 boards nothing else did; no measurement on the tiers found [R]. The cheapest possible capability gain | S | Boards gained and boards lost at equal work, clean by KiCad's DRC; if it gains, a portfolio variant, else a recorded negative |
| C2 | **Pin and gate swap: feasibility experiment first.** Fixtures where swaps are legal by construction (identical gates of a multi-unit part, resistor-network pins, a connector-to-MCU bus on interchangeable GPIO) and a "free assignment" oracle: measure routed count, vias and layers with and without the freedom. Build the pass only if the gain is large | Vendors claim fewer crossings and layers; **no independent number found** [W]. KiCad 10 now applies swaps with annotation [W]. Wrong swaps break designs, so the eligibility list must be explicit (a file or the library), never guessed | Experiment S, pass L | Experiment: a table of routed / vias / layers with and without the oracle on at least ten boards. Build only if a median gain is clear; the pass writes swaps as a proposal file and applies them only when asked |
| C3 | **Pours and a layer-count advisor.** Create a ground (or power) pour on a free inner or back layer when a board has none; try 2, 4 and 6 layers and report the least that completes | doc 05 §18 says creating pours is "a possible feature (not built); it would close a few boards, not most" [R]; a layer count is a direct cost | M | On PCBench boards with no zones, the count completed with a generated pour vs without, DRC clean; the advisor's answer matches a brute-force run |
| C4 | **Repeated-channel replication.** Detect identical sub-circuits (graph isomorphism on the netlist, same footprints), route one, replicate its copper by transform, route the rest | Audio mixers, 3-phase drives, LED and ADC channels are common [A]; KiCad's multichannel tools and design blocks do it by hand [W]; `multichannel_mixer` is a fixture [R] | L | A research spike first: how many fixture boards contain a repeated block at all. Build only if several do |
| C5 | **Fan-out at packages (the failure class).** After C1, classify the dense-package failures of tiers B–D by cause (pin boxed in, via sites, layer count) and fix the largest class | The M9 gate is unmet at 41 %, and doc 05 says what fails is fan-out [R]. Without the classification the fix is a guess | Classification S, fix L | A table of failures by cause; the fix is chosen from it |
| C6 | **Pair tuning together** (both halves meandering, length-match of a pair to a bus), pairs ending on routed copper | doc 05 §15 lists both as not built [R]; the "crossovers for swapped pairs" item of the untracked `FEATURES.md` is partly done (pair twists, §15) | M | Pair fixtures: coupled share and skew within the limit with the pair tuned as one |
| C7 | **Large-board set-up time** (135 s on LeeChee): profile the obstacle queries, build the index once | Slow set-up is a blocker for the dense 8–12 layer boards N4 names [R] | M | Same output bytes, set-up time down by a stated factor on the largest five boards |

### Group D — Interaction, agents, explanation

| # | Candidate | Why | Effort | Gate |
|---|---|---|---|---|
| D1 | **Assistive use inside KiCad.** Route the selected nets or the area under a rectangle from the plugin, with a warm engine (`tracemakerd`) that keeps the board and caches | Doc 01 says users finish by hand in pcbnew; the plugin starts the engine afresh each run [R]; KiCad 11's headless IPC [W] would let it run unattended | M–L | A single-net route from the plugin within a stated latency on `multichannel_mixer`; still one undo step |
| D2 | **Engine-grounded agent API** (a tool interface, such as an MCP server, over the transactions: route a connection, rip a net, check, score, undo; every commit still passes the exact check) | PCBWorld's result is that agents with engine feedback beat open-loop and grid RL [W]; M16 found passive hints gain nothing [R], so the active version is the open question | M for the interface, value unknown | **Stop rule agreed in advance:** an agent loop (the rule-based advisor as the baseline agent) must route more than the plain run at the same compute on a held-out half; if not, the interface is kept as a library and nothing more is built |
| D3 | **A run report for designers.** One HTML / markdown file: what was routed, what is open and why (stuck report), which rules were read and which were not, the SI audit, the DRC comparison, the options used and the seed | "See why and audit quickly" is how buyers judge these tools [W, self-reported]; the pieces exist as separate outputs [R] | S–M | A report from `route --report FILE` for the four plane boards, every number traceable to a JSON field; reviewed by someone who did not write it |
| D4 | **Viewer control channel**: pause, step, seek on a recording, click a net to route it first, minimap | Not built [R]; value is explanation and debugging more than routing quality | M | Seeking in a recording within one second on the largest log |
| D5 | **Leftovers from #37 / #38**: `--view-token` / `--view-insecure` in the plugin and Python module, TLS (or a documented tunnel recipe), `--si-rules` map ignoring the antipads of vias the route adds | Named limits in the issue comments [R] | S | The plugin and module accept the flags; the antipad limit has a test |

## 5. Order (after the answers of §7)

The audience is hobbyists first, with high-speed work limited to the Kookabus boards; KiCad 11 support is wanted; a proposal-only pin swap is
acceptable; the agent interface is wanted, with the stop rule of D2. That puts install and measurement first, then the session server that the
agent interface and the KiCad assistant share, then KiCad 11 (due about February 2027 [W]), then the hobbyist wins, and the high-speed work last
and only as far as the Kookabus boards need it.

| Milestone | Candidates | Why here |
|---|---|---|
| **M17 — Installable and measured** | A2 prebuilt releases and plugin archive; A1 PCBWorld-Bench run; C1 `--relax`/`--txn` on the PCBench B–D failures | Hobbyists cannot use what they cannot install; the other two answer, cheaply, how TraceMaker does on boards nobody tuned it on, and whether a known capability is a free gain |
| **M18 — Session server and agent interface** | D2 (the agent API) on top of a long-running board session (`tracemakerd`, the core of D1) | Asked for. One session process serves two users: an agent that routes connection by connection, and the KiCad plugin that routes the selected nets without restarting the engine. The stop rule of D2 decides whether anything beyond the interface is built |
| **M19 — KiCad 11 readiness** | A4 made a milestone: file format, DRC parity and plugin for 11 | KiCad 11 is expected about February 2027 [W]: headless IPC (`kicad-cli api-server`), plotting and export through the API, no bundled Python. No official file-format change list was found [W], so the first task is the watch job, the second is reading a release candidate when one exists |
| **M20 — Hobbyist wins** | C3 pours and a layer-count advisor; D3 run report; C2's experiment and a proposal-only pin swap; C5's classification | Two-layer and four-layer boards are the common case; the layer count is a direct cost; a report makes a run auditable |
| **M21 — High speed for the Kookabus boards** | A3 reduced to the Kookabus boards; B1 tuning profiles; B2 time-domain matching; B3 the audit loop; A5 | Only as far as those boards need. The files must be found first (§7) |

C6, C7, C4 and B4 wait for a board that needs them.

## 6. Considered and not recommended now

- **A learned or RL router.** PCBWorld's authors say learning-based methods are not yet competitive with rule-based routers [W], and M12 measured that learned ordering and congestion models would learn little here (doc 05 §25) [R].
- **GPU global routing / GPU DRC broad-phase.** Measured to not pay (D55, D56) [R].
- **Signal-integrity simulation.** A non-goal (doc 01). The useful, cheaper form is to export what an external field solver needs (stackup, geometry), not to build one.
- **A gridless tile-plane arm.** Its measured upper bound is a few connections on the boards tried (doc 05 §25) [R].
- **Rigid-flex.** No demand in the repository or the sources read [A].
- **A hosted service.** The determinism and "your board never leaves the machine" are strengths; nothing here argues for it [A].

## 7. Decisions (2026-10-15)

| Question | Answer | Effect |
|---|---|---|
| Who is it for? | Hobbyists mostly; some high-speed users, "just the Kookabus boards" | Install, assistance and the layer count come before signal integrity; A3 shrinks to the Kookabus boards and B1–B3 are scoped to them |
| Boards you may keep | The Kookabus boards | **Open:** I found no Kookabus KiCad files on this machine (`~/kookabus-render` holds renders and promo tooling, `~/promo_render` the promo videos). Where are the `.kicad_pcb` files, and may they go in the repository (or a fetch script)? |
| KiCad versions | Support KiCad 11 | M19; the version-drift watch (A4) starts first |
| Pin swap | A proposal-only pass is acceptable | C2: a proposal file for review; the pass never writes swaps into a board. The feasibility experiment still comes before the pass |
| Agent interface | Do it | M18 with the stop rule of D2: if an agent loop does not route more than the plain run at the same compute on a held-out half, the interface stays a library and nothing more is built |

## 8. What could make this plan wrong

- B1 leans on KiCad 10 adoption: if the Kookabus boards (and hobbyists) do not define tuning profiles, B1 matters little. A3 will show it, and M21 is last for that reason.
- PCBWorld's boards may be mostly simple, so A1 could look good and teach little; the failure classification is the useful output, not the percentage.
- C1 may find nothing: `--relax` may need the breakout structure to help. A recorded negative still removes a guess.
- Vendor comparisons are self-reported; the pull toward "AI layout" features may be marketing rather than need.
- All effort figures are guesses from past sessions.

## 9. D3 built: the run report (2026-10-24)

`route --report FILE` writes one HTML (or Markdown) file per run, rendered from the route summary alone, so every number in it is a JSON field
(decision [D136](decisions/D136.md), how-to [Read a run report](how-to/run-report.md)). It covers the candidate's list: what was routed; what is open
and why (the stuck report of doc 17 §3 for the final result, with what each cause means, cut proofs, pins that cannot escape their package,
and the items the refilled board leaves unconnected); the rules read and not read; the SI audit (critical nets, pairs, buses, return paths);
the DRC of the board before and after (TraceMaker's DRC, zones refilled); the options as given and the seed. `tracemaker report` renders it
again from a saved summary.

Gate, as far as it goes (`bench/records/m20-run-report`): reports for all eight plane-tier boards, `--soft-zones --si-rules`, 3 M
work. No routing error added on any board; the unconnected count after the refill equals the report's own DRC count on every board. A unit
test checks every value of the HTML against its JSON pointer and that the renderer's own words hold no number. The extra work after the
route took 0.1 to 2.1 s per board. Options off, the quick tier is byte-identical to `main` (30/30).

Not met yet: the review by someone who did not write it. interf_u, which on 2026-10-24 spent more than 20 minutes on one core after its
portfolio, finished in 128 s on 2026-10-27 after D137's GPU back-off (the stall was the GPU fallback cliff), and RoyalBlue54L-Feather was
re-run under `--time 3600` (72 s, not time-limited). Found on the way: under load the default 120 s time limit, not the work budget, ended
some runs, and their results moved between runs; the summary now says so (`time_limited`) and the report warns.

Outside review (2026-11-08, [D177](decisions/D177.md)). A separate AI agent, with no part in writing the code, read the eight boards'
reports, summaries and logs and the how-to (`bench/records/m20-run-report/outside-review.md`); it is not a human review. Every number
matched its JSON field and the log. It found seven wrong statements: congestion described as "fixed copper encloses a pad" while the
run's exact proof (`why_open`) said no pin was walled in, and that proof left out; two USB pins of RoyalBlue called unescapable although
routed (the package analysis's 40 µm lattice; now confirmed pin by pin with the exact proof); starved thermal reliefs missing; the relax
rescue's legalising round explained as "the run ended"; a rescued run's work reported as 0 (the work of a run of rounds is now summed over
its rounds); the narrower-via hint left in the log; an SI sentence claiming checks that did not run. All seven are fixed, and most of the
misleading and unclear points (README §4 lists each finding and what was done). The routed copper is unchanged (byte-identical to `main`
057ee82 on the boards compared). The task stays open for a human designer's read of the fixed reports: the AI review checked the reports
against their data, which a person reading them to decide what to do next may still find wanting.

## 10. C3 built: generated pours and the layer-count advisor (2026-10-27)

`route --pour auto|NET@LAYER` adds a ground (or named) pour to a board without zones and routes with soft zones;
`route --copper-layers N` and `tracemaker layers` change the copper layer count; `route --try-layers 2,4,6` routes each
count, fewest first, and writes the first that completes (doc 05 §53, decision [D138](decisions/D138.md), records in
`bench/records/m20-c3`).

Gate: the advisor's answer equals a brute-force run (each count converted, routed and judged by KiCad) on 28 of 28
board-and-option pairs (14 two-layer boards, with and without a pour): met. Boards completed with a generated pour
against without: 0 against 0 on the 33 non-clean tier B to D boards at their own layer counts (open connections after
the refill 1,368 → 1,290), and 1 against 1 at 4 layers, 2 against 1 at 6 on the 14. The candidate's estimate holds: a
pour closes few boards. On two layers the plane is cut up by the tracks that share its layer; the pour's thermal spokes,
KiCad's default, were starved on 22 boards, so the pour connects pads solid.


## 11. C2 measured: pin swap is not worth a pass (2026-10-27)

`bench/pin_swap.py` gave each board an oracle's freedom: connector signal pins and resistor-array resistors taken as swappable by
construction, the nets assigned to them by a minimum-cost assignment of pad-to-net distance, the board routed as designed and as
swapped at the same work and judged by KiCad (doc 05 §56, decision [D141](decisions/D141.md), records in `bench/records/m20-c2`).

Gate (a table on at least ten boards): 30 boards. On the 20 failing tier B-D boards with a group, open connections 982 → 978 (five
boards better, five worse), vias −3 %, length −1 %, none clean either way; on the 10 quick boards with one, 27 → 26 open and 7 → 6
clean. The median gain is zero, so the proposal-only pass is not built and C2 is closed. The oracle is an upper bound: a real design
can swap fewer pins.

## 12. M19 started: the KiCad drift job (2026-10-27)

`scripts/kicad_drift.py` and the weekly workflow `kicad-drift.yml` (decision [D142](decisions/D142.md), records in
`bench/records/m19-drift`): the newest `kicad/kicad` release, and the newest release candidate when it is newer, upgrades four boards
to its own format; this build must re-write them byte for byte, match kicad-cli's DRC counts on the routing-relevant types, and write
a routed copy kicad-cli finds no new error type in. 4 of 4 pass on KiCad 10.0.6, 10.0.7 (released 2026-10-18) and the image tagged
`nightly`, which turned out to be a 10.0 release candidate from February, so the job reads the version tags instead of trusting that
tag. No KiCad 11 release candidate exists yet; the format, DRC and plugin work of M19 waits for one, and the job will check it the
week it appears.

## 13. C5 classified and fixed: strict searches from the crowded end (2026-10-27)

`tracemaker causes` routes each open connection of a routed board again alone, with other nets' copper removed near its ends, away
from them or everywhere, and names the first change that lets it route (doc 05 §55, decision [D143](decisions/D143.md), records in
`bench/records/m20-c5`). On the 33 failing tier B-D boards (1,320 open on the board as it is): other nets' copper passing through a
pin's fan-out region 444, the package's own fan-out 335, a channel away from the pins 259, no path even alone 182, both 51, pins that
cannot leave their package 49; 684 of them at dense packages. Two more layers close 124.

The largest class is near the pins, and the work profile says why it is not repaired: 17 boards spend their whole budget in failed
strict searches that flood their window before finding the *target* boxed in, and never negotiate. Starting each strict search from the
more crowded end proves a boxed-in pin at once. In four of the portfolio's eight variants (all eight lost two clean boards), by
default: open connections on the 33 boards 1,383 → 1,220 (KiCad 1,368 → 1,204; 18 boards better, 6 worse; one completes); the other
sets in the table of doc 05 §55. Gate (a table of failures by cause; the fix chosen from it): met.

## 14. B3 built: `--si-rules` closes the audit loop (2026-10-27)

With `--si-rules`, the reference-return audit runs on the critical nets after routing; every layer change it finds with the same plane
net on both sides and no via of it within 5 mm gets a return-path stitching via (the stitching pass of doc 05 §39.3, as a
transaction), the audit runs again, and the report names each unstitched change and each detour over 2 mm with its place
(`--no-si-stitch` turns the stitching off; doc 05 §57, decision [D144](decisions/D144.md), records in `bench/records/m21-b3`).

Gate (doc 18 §4 B3): on the plane boards unstitched layer changes of critical nets fall, 0 added DRC errors, quick/mid/planes unchanged
with the options off. Not met on the plane tier, because there is nothing to fix there. Under `--si-rules` routing, one change stays without a return via in
every seed (StickHub, with no plane copper on one side, which a via cannot fix). The other option sets leave 2 to 7, so the
`--si-rules` routing already avoids them (`bench/records/m21-a5`). The pass is shown working on a constructed board (doc 05 §57),
and no KiCad error was added in any run. A3's modern-boards set does not exist yet (the Kookabus files are still missing).

## 15. B1 built: KiCad 10 tuning profiles (2026-10-28)

The project reader reads KiCad 10's tuning profiles and compiles KiCad's implicit width and pair-gap rules, so the engine's DRC
judges profiled tracks as KiCad does. Single-ended profiles are routed at their widest width and narrowed afterwards to each layer's
width. Differential profiles keep their pairs on the layers that share one width and gap (doc 05 §58, decision
[D145](decisions/D145.md), records in `bench/records/m21-b1`).

KiCad 10.0.6 was measured where its behaviour and its source disagree, and the engine follows the behaviour:

- an ignored profile rule still decides the width check;
- `hasExactNetclass` never matches in a user's rule;
- the coupled clearance at the profile's gap covers tracks, not pads.

The DRC parity corpus has four new cases, and all 220 match KiCad.

Gate (doc 18 §4 B1):

- Boards with profiles route with each layer's profile width: met for single-ended profiles, and for pairs on the layers they keep.
- `kicad-cli` with `tuning_profile_track_geometries` enabled adds 0 errors: met on the two boards given profiles. On RoyalBlue,
  routing with the single-ended profile alone is the same as without one. The pair profile costs 5 of 147 connections.
- Parity corpus extended: met.
- Options off byte-identical: the quick tier at the end of the night (morning report).

No real board with profiles exists in the fixtures; the delays are left to B2.

## 16. A5 settled: `--si-rules` keeps critical-first (2026-10-28)

Five seeds of #24's options on the plane tier (decision [D146](decisions/D146.md), records in `bench/records/m21-a5`). No
critical-net measure moves with the seed. `--critical-first` routes 27 of 28 critical nets against 23 to 25 without it, including
RoyalBlue's crystal net and debugger USB pair, at 6 connections of the other nets. The via and split costs alone save a few vias and
crossings on common nets, and nothing once critical-first is on. `--si-rules` keeps all three, and defaults stay off. Gate (settle
the defaults on five seeds): met.

## 17. B2 built: time-domain matching (2026-10-28)

The engine measures a net's length and delay as KiCad 10.0.6 does, quirks included, and checks `length` and `skew` rules in ps against
the delay. The router tunes nets into ps windows and skew groups, weighting meanders by each layer's delay per mm. The DRC now also has
KiCad's diff-pair coupling test, and the router avoids coupling-gap errors (doc 05 §59, decisions [D147](decisions/D147.md) and
[D148](decisions/D148.md), records in `bench/records/m21-b2`).

Checking B2 against KiCad showed that B1's fixtures were judged by a KiCad that read no profile, because their net settings were at
schema 4. Rejudged (doc 05 §58), B1 needed profile inheritance from Default, the pair width from a single-ended profile, and no
neck-down on profiled nets. A single-ended profile on Default costs RoyalBlue 23 of 147 connections. The pair profile left 5
coupling-gap errors at its USB-C connector. The router now avoids them (D148) and still routes 104 of 147 connections.

Gate (doc 18 §4 B2):

- A DDR-style generated fixture within tolerance by KiCad's DRC, in delay: met. ddr8's 20 window and skew errors are now 0, and the
  `delay_tuning` test checks this.
- Two real boards within tolerance in delay: met on interf_u (four memory-data lanes: 7 errors before, 0 after) and RoyalBlue (the
  debugger USB pair: 1 before, 0 after), both given profiles and rules by `make_fixtures.py`, at the same routed counts. No fixture
  board has delay rules of its own.
- The measurement itself: KiCad's QA board to 0.01 ps; 325 of 329 nets on four demo boards to under 1 µm. Four branched power nets
  differ, where 10.0.6 depends on pointer order.

## 18. Finishing the last connections: research and plan (2026-10-29, M22)

The user asked what would take hard boards to 100 % routed. They had seen vias placed too close to footprint pins, connections that would
route with two vias and a run on another layer, and paths that must first go the other way. A research round read the literature (escape
routing, pin access, multi-layer search, negotiation), the source of Freerouting, tscircuit's capacity autorouter and KiCad's PNS router.
It also measured 349 open connections on seven failing boards of the 0.12.1 release run, each routed alone on a copy of its final board
(decision [D155](decisions/D155.md); report, notes and the `viastudy` harness in `bench/records/m22-research`).

What the boards say:

| What the open connection needed to route alone | Connections (of 349) |
|---|--:|
| Nothing: it routes on the final board, most with 0-2 vias (never attempted, ripped and not re-routed, or tried only while boxed in) | 139 |
| More search: the whole-board window or more work (long detours, median 4-12 vias) | about 15 more |
| Other nets' copper within 2 mm of its pins removed (mostly tracks; vias alone rescue 46 of 288) | 144 more |
| Enclosed even with the whole board, any number of vias and every option | about 52 |

The search is not blind to layers: a via is possible at every lattice point and the cost-to-go field prices vias on every layer. What it
lacks is a reflex. When it proves a pin boxed in, it moves on instead of clearing the space around the pin, and four of the seven boards
never reached negotiation. Freerouting's recent gains come from the same place (`LastMileBlockerRipup`, `RetryNeighbourhood`: foreign copper
ripped around open pins in a radius growing from 1.5 to 12 mm). None of the open routers prices other nets' vias in a footprint's escape
region during the main route; on these boards that would help CoreOne and kitspace_d20 only.

Plan (M22), in order. Each change sits behind an option, off until measured:

| # | Change | Evidence | Effort |
|--:|---|---|:--:|
| 1 | **Proof-triggered pin rescue**: a pin proved boxed in by routed copper gets its neighbours within ~2 mm ripped, is routed first, and the victims are re-routed, as a transaction; on failure a seeded victim order and a radius growing toward ~12 mm | copper near pins rescues 155 of 288; 229 of 526 open boxed in with no negotiation; `--lns-open` never got budget | M |
| 2 | **Leave nothing unattempted**: when the main loop ends, retry every ripped-not-re-routed and never-attempted connection on the current copper | 139 of 349 route alone on the final board | S |
| 3 | **Whole-board attempt for window misses** (never for proved enclosures) | whole-board window rescues 78; "no path in window" 133 of 526 | S |
| 4 | **Informed pad-to-plane searches**: a lower bound to the net's fill, the late proof, planning to nearby same-net copper; `causes` fills zones as `route` does | pad-to-plane search floods to its 3 M cap (PoE switch C115.2, C123.2: 1.2 mm stubs) | S-M |
| 5 | **D153 via retry only after budget misses**, against an equal-budget control | enclosure proofs do not depend on prices | S |
| 6 | **Escape plan in more variants, then a via-only cost in dense pins' outward cones** | CoreOne vias 0.31 mm from open pins against 0.65 mm from routed ones | S, then M |
| 7 | **A tight via state and off-lattice via sites** | the via margin has no tight fallback; neck-down vias carried 5 of CoreOne's 10 via rescues | M |
| 8 | **Research: a via-site and layer planner** for dense packages and buses (pin access points, via exclusion, crossing and layer planning) | PAO, Bayless 2016, Haas 2026; start only if package fan-out is still the largest class | L |

The user's "widen and randomise the last traces" is item 1's escalation: what widens is the radius and the order of what is ripped around
one proved-stuck pin, seeded, not the search's cost weights (those were measured and lost, doc 16 §11).

Gate: at least 15 % fewer open connections on `pcbench-bd-fail` at 10 M work, judged by KiCad; no clean board lost; `quick` and `mid`
byte-identical with the options off.

Items 1 and 2 (and part of 4) were built and measured on 2026-10-29: at the same budget, plain routing beat them (7,193 against
7,185 routed on ten failing boards; doc 05 §63). They stay as options, off.

The rest of the plan was developed on one board, `mini_mass_prog_bench_prog_rig`, and then measured on the ten (2026-10-30, D156,
doc 05 §64):

- Item 7, as a via shove that moves other nets' vias near a boxed-in pin: mini_mass 986 → 987.
- Items 3, 5 and 6 were also built.

With `--via-shove --escape-all` the ten boards route 7,197, against 7,175 for the base and 7,193 for the base at 22 M. Open
connections fall 3.5 %, short of the 15 % gate. The whole-board window (item 3) and the via penalty (item 6) lost, and stay off.
Item 8 remains: on mini_mass the open pins are boxed in by their neighbours' tracks.

Item 8 was then built as fan-out heads (D157, doc 05 §65): before routing, the pins of a dense four-sided package get the first
millimetres of their routes as the designer lays them, straight or in staggered 45-degree bundles. mini_mass goes from 986 to 989
(the designer's own heads give 990). On the ten boards it nets zero (7,175, as the base) and stays off. On CoreOne even the designer's own heads do not help (785
against 787), so a better rule for the heads was not pursued.

Item 4 was finished on 2026-11-13 (D179, doc 05 §78): the bound pays a via off the plane's layer and `causes` fills zones as `route`
does. On the 33 gate boards at 10 M work `--plane-informed` gives byte-identical boards to the base.

State of M22: all eight items are built and off by default. The best arm,
`--via-shove --escape-all`, cuts open connections by 3.5 % against the 15 % gate. Every repair so far lands within a few connections
of the base given about 10 % more work, so more search per second is the stronger lever.

## 19. A3 done: the Kookabus boards (2026-11-08, M21)

The Kookabus files are in the private repository `DingoOz/kookabus` (no licence), so §7's "may they go in the repository" is answered with
a fetch script, not a copy: `scripts/fetch_fixtures.sh kookabus` clones it at a pinned commit into `bench/data/kookabus` and
`bench/sets/kookabus.txt` names the six boards with a layout (decision [D176](decisions/D176.md), records `bench/records/m21-a3`). They are
2-layer boards (one 4-layer: the motor driver Kookabus-06) for I2C, power, motor and LoRa, with custom clearance rules and **no tuning
profile, length, skew, delay or impedance rule**, as §8 feared: B1 and B2 have nothing to act on here, and M21's gate is met only
vacuously. The SI audit finds Kelvin current-sense pairs and one crystal; it also marked a charge-only USB-C socket's unused D+/D- pins
(single-pad nets) as critical, which D176 fixes (a critical net needs two pads).

At 3 M work with `--refill`, 1 of 6 boards is clean (Kookabus-03) and completion is 85-100 %, with no routing error added, against six
DRC-clean designer layouts; `--si-rules` changes almost nothing and `--diff-pairs` costs completion on three boards (Kookabus-06's sense
pairs coupled 95.9 %, the designer's 42.6 %). What these boards need is completion (M22), not high speed. The one real high-speed Kookabus
design, the CSI-2 vision board Kookabus-05, has no layout yet; it is the board to revisit B1/B2 on.

## 20. Group E: from routed to finished and usable (research, 2026-11-13, D183)

Asked for after the roadmap's workable items were done: which new features help a KiCad user end with a board that is fully routed **and**
useful. Two sources, read the same day. **[R]** this repository's records: the 2026-11-13 tier runs (`bench/records/m17` §5), M22 and doc
20, the closure loop (`bench/records/closure`), the plugin and its docs. **[W]** user threads (KiCad forum, EEVblog, Hacker News, Hackaday
comments, one r/KiCad post through a mirror: anecdotal) and tool pages, mostly vendors describing themselves (self-reported).

### 20.1 What the evidence says

- **Completion is a search-throughput problem, not a placement or rule problem [R].** Of 740 pins open on the eleven boards the 120 s tier
  run left open, 735 are classed *congested* (more search or more layers), 5 *neck_down*, none walled in (`why_open` in each
  `*.route.json`). M22 found every repair within a few connections of the base given about 10 % more work (§18). Nothing new to propose
  here beyond what §18 already says: more search per second.
- **A routed board is not yet a usable one [R].**
  - **Power at signal width.** robomezzi's power was routed at 0.25 mm where its designer used 0.6 to 2.5 mm, and the closure loop's
    safety check passed only with the designer's widths (`bench/records/closure`). `--widen-power` (doc 05 §39.1, D092) widens *after*
    routing where room is left, so it cannot get back a channel that signals have already taken. It is off by default, and it has no
    target unless one is stated.
  - **Style.** Tier B has 2,472 off-angle segments against the references' 853 (`txn-base-tierB/report.md`).
  - **Stale fills.** The written board keeps its old zone fills: the user refills (B) before DRC, and with the plugin's refill that is a
    second undo step (`kicad_plugin/README.md`).
- **The plugin is configured by environment variables before KiCad starts and reports to stdout [R]** (`kicad_plugin/tracemaker_route.py`).
  There is no dialog, no saved per-project setting, and no report the user is shown.
- **What users ask for, in order of how often it came up [W]:**
  1. less cleanup than routing by hand;
  2. routing inside KiCad, with control;
  3. route this net or region, keeping the rest;
  4. respect power and pours;
  5. DRC-clean output;
  6. constraints from the design's intent, not typed in;
  7. "routed is not works": return paths, IR drop, decoupling.

  Freerouting 2.5 (October 2026, self-reported 75 % clean on PCBench) now has a KiCad 10 IPC mode, pour awareness and an MCP server.
  Quilter generates power pours and shows IR drop. Flux sizes power traces from current. DeepPCB and VelaTrace check each route with DRC.

### 20.2 Candidates, in the order to build them

| # | Feature | Evidence | Size | Gate |
|---|---|---|---|---|
| E1 | **Power nets wide from the start.** Supply nets (from component rules and net names) get a target width (stated, IPC-2221 from a stated current, or a default) and are routed at it, necked down to the class width only where the wide track does not fit; `--widen-power` then tops up | robomezzi 0.25 against 0.6-2.5 mm; `--widen-power` ran with no loss on 30 quick boards but only widens where room is left [R]; user point 4 [W] | M | On boards whose designer drew power wider than the class width: length of power copper at its target width up, with completion and clean count equal at equal work (KiCad-judged) |
| E2 | **The plugin as a KiCad tool:** settings saved per project (a `<project>.tracemaker.json` the plugin reads; no environment variables needed), zones refilled in the same commit as the routes (one undo), and the run report written next to the board and opened in a browser | §20.1 plugin [R]; user points 2, 5 [W] | S-M | In the GUI round trip: one undo removes routes and refill; the settings file changes the run; the report opens |
| E3 | **Fewer off-angle segments:** a cleanup pass that replaces off-angle and short jogs with 0/45/90 runs where the exact check allows | 2,472 against 853 [R]; user point 1 [W] | M | Off-angle segments down by a third on tiers A-B at no loss of routed connections or added DRC errors |
| E4 | **Return-path check in every run report:** the reference-return audit exists (doc 05 §42, issue #7: voids, splits and layer changes, measured), but it analyses only nets that are named. The open part is choosing the nets automatically (clocks, buses, pairs, component-rule high-speed nets) and putting the result in the run report | user point 7 [W]; doc 05 §42 analyses nothing by default [R] (the first draft of this row missed §42) | S | In the report of every planes-set board; no flag on boards whose audit is clean |
| E6 | **A time limit that means the whole run** (found while building E2): `--time` is given again to each relax rescue pass (D160, D163), so a board left open takes about three times what the user set (plugin, `--time 60`: 325 s). A total budget split between the plain run and the rescue, or the plugin saying how long it may take | `bench/records/m17` §5, `bench/records/m23-e2` [R] | S | The plugin's run ends within its stated time, with completion at equal time no worse than now |
| E5 | **Throughput** (the §18 conclusion): profile the 120 s runs of the eleven open boards and cut the cost per expansion | §20.1 completion [R] | L | More routed at equal wall time on the open boards, results byte-identical at equal work |

Not proposed: IR-drop simulation (a pour-resistance estimate could follow E1, after E4); fab and assembly checks (JLCPCB rule sets exist,
D146; CPL/BOM export belongs to KiCad plugins that already do it); a learned router (§6).

**E1 built (2026-11-13, D184, doc 05 §79).** `--power-width MM`, off by default. On 30 boards whose designers drew power wide, supply copper
at ≥ 0.5 mm goes from 20 % to 94 % (the designers: 84 %), with 21 clean boards before and after, no error added, and −2 of 4,038 connections
(`bench/records/m23-e1`). E2 makes it a plugin setting.

**E2 built (2026-11-13, D185).** Both KiCad actions read a per-project `tracemaker.json` (environment variables still win). The plugin's
defaults route power at 0.5 mm and open the run report in the browser. In KiCad 10.0.6, one undo still removes the routes, and a refill
cannot join that step: called inside the open commit it is still its own step (`bench/records/m23-e2`). E6 was added because of what this
run showed.

**E3 built (2026-11-13, D187, doc 05 §80).** `--octilinear` splits off-angle tracks into 0/45/90° doglegs where the exact check allows. On
tiers A-B, off-angle segments fall by 39 % (3,659 → 2,245) with routed, clean and DRC errors unchanged: the gate is met with legs down to half a
track width. Off in the engine, on in the plugin (`bench/records/m23-e3`).

**E4 built (2026-11-13, D188, doc 05 §81).** On a board with a plane, the nets `--critical-auto` would find are audited after every route,
report only (the copper is byte-identical), and the run report flags only a return-path fault. On the planes set every board's report has the
section: 2 boards flagged, 2 clean, and 4 with no critical net (`bench/records/m23-e4`).

**E6 built (2026-11-13, D186, doc 05 §82).** `--time-total T` is one limit for the run, with the plain run getting 0.75 of it; the plugin
uses `--time-total 120`. At equal wall time it routed 111 more of 16,935 connections than the per-stage limit. The gate is met in part: the
run ends near its stated time (median 124 s for 120 s) and no longer at three times it, but the relax pass's legalising stage can still overrun,
by up to 28 s on these boards (`bench/records/m23-e6`). That run shared an overloaded machine; on a quiet one the 33 boards end at a
median of 123 s and at most 134 s (`bench/records/m23-e5`).

**E5, first step (2026-11-13, D189, doc 05 §83).** More search does route more: 8× the work leaves 41 % fewer connections open on the 33
failing boards. The CPU field now skips rows that cannot change: field cells cost half as much (25-41 ns instead of 53-79), and runs are
3-27 % faster with byte-identical results. At equal wall time the gain is below the noise (+13 and −18 of 16,935), so the gate is not met.
What is left: the search loop, the routed-copper checks and the fixed-copper codes, each under a sixth of the time, and none with a single
large cost.

## 21. Group F: the srj20 boards that never finish (2026-11-17, D191, M26)

After the ramp campaigns of 2026-11-15 to 11-17 (`bench/records/srj20-ramp-2026-11`), 189 of the 200 srj20 boards have been routed clean at
least once. Eleven never have: 152, 040 and 070 at 2 open, 120 at 5, 064 at 8, 176 at 9, 008, 144 and 200 at 14, 088 at 17, 032 at 18 (105
open connections in all). The campaigns on the 15 boards that had never finished tried warm restarts from the best boards, looser starting
clearances, new seeds, large neighbourhood search on the open pins, island slack, a fresh ramp, routing the always-open connections first,
and per-layer direction penalties. Four boards became clean (128, 103, 072, 096) and 070 went from 3 open to 2. The rest are fixed points. Re-routing a
board that is already legal at the real rules almost never changes its open count.

### 21.1 What the pictures show

Each open connection of each board's best result was drawn and measured (`images/` in the record; the page of close-ups was published):

- **No room for the via.** 95 of the 105 open balls have none of their four dog-bone via sites free: another net's track or via is closer
  to the site than via radius plus clearance.
- **Vias everywhere but on the sites.** The best boards have 300-360 vias, 3-4 per connection, and 60-80 inside the BGA, of which only 1-9 sit
  on a dog-bone site. The rest cut both the row and column lanes under the package, so no straight run under the BGA is left.
- **Outer balls boxed in from outside.** 38 of the 105 are on the outer ring, closed off by vias of inner balls placed just outside the
  package.
- **Long, crossing connections.** The open connections run 9-21 mm, mostly to the opposite side of the board. The number of straight-line
  crossings between connections ranks the eleven boards 1-9, 11 and 16 of 200 (median 1,242, against 171 for the boards that were always
  clean).

The escape plan (§12 of doc 05) already reserves a dog-bone site per inner ball (version 1, in two of the eight portfolio variants) or plans them
by min-cost flow (version 2, `--escape-flow`, opt-in). But in negotiated searches a corridor only costs other nets 2× to cross. It is released
when its pin connects, and the relax and ramp stages re-route through it, so in the final boards the sites belong to other nets. A
stronger direction penalty per layer made things worse on every board tried: 040 9 against the control's 6, 152 6 and 5 against 4, 070 6 and 7
against 5. It is the fanout's via sites that need protecting, not the layer directions.

### 21.2 Candidates, in the order to build them

| # | Feature | Evidence | Size | Gate |
|---|---|---|---|---|
| F1 | **Find where the sites are lost.** Per board and stage (escape plan, first route, negotiated rounds, relax legaliser, each ramp step), log which net's copper takes each dog-bone site of a ball that ends open, and whether that ball had a reservation | §21.1: the plan exists but the sites end up taken [R] | S | A table for the eleven boards naming the stage and the kind of search that took each lost site |
| F2 | **A site stays reserved until its ball connects.** Each used ball gets its dog-bone site from the version-2 site flow (step 2 only, without the long channel corridors that lost on logicbone). Other nets' vias may not take it in any search, including negotiated rounds, the relax legaliser and the ramp; their tracks may cross the site only on the far layer. The site is released only when the ball connects, and reserved again if that connection is ripped up | 95 of 105 open balls have no free site [R] | M | On the eleven boards: open connections down by half at the srj20-never budget, with ≥ 3 of them clean. No srj20 board that is clean at the standard budget lost |
| F3 | **A via-free band round the package.** Outside the array, a band of `--fanout-band` mm (about 1 mm; to be measured) in which only the outer two rings' nets may place vias | 38 of 105 open balls are outer-ring balls boxed in by inner balls' vias [R] | S | Outer-ring open balls on the eleven boards down by two-thirds, no clean board lost |
| F4 | **Move a blocking via.** Repair for a ball whose four sites are all taken: shift each blocking via of another net by up to 1 mm along its own tracks (re-joining both sides), check it exactly, then route the ball. Commit only if the routed count goes up (rule 4) | sample152 bga_conn_061: three other nets' vias sit against the BGA's west edge; 0.5 mm further out frees its site [R] | M | Closes at least one of the 2-open boards (152, 040, 070). Never commits a worse board |
| F5 | **Fewer vias per connection.** Measure vias per connection, then make a via on a breakout board dearer, or cap layer changes per connection at two, so most connections use one via (the dog-bone) or two | 300-360 vias for 80-108 connections (3-4 each) [R] | S | Vias per connection on the eleven boards from 3-4 to under 2, with no more open than with F2 alone |
| F6 | **Lanes under the package.** Plan straight row and column lanes on the far layer between the reserved via sites (version 2's step 3 grid) and give the long cross-board connections a cost bonus for using them, not a reservation | Six of 176's nine open, 10 of 008's 14, 11 of 088's 17 and 12 of 200's 14 cross to the opposite side [R] | M | Combined with F2 and F3: open cross-board connections down by half |
| F7 | **Long, crossing connections first.** Order connections by length and crossing count once their sites are reserved. Routing the always-open nets first on its own gets those nets routed but leaves others open instead (040 12-15 against the control's 8, 152 8-17 against 7) | first-nets experiment [R]; a designer routes the long ones first | S | Better than F2 + F3 without it on the eleven boards |
| F8 | **The best board includes the warm start.** `router.cpp` keeps `best_final` only from states reached at the real rules after the ramp, so an arm can return a worse board than it was given. Start `best_final` from the warm board when that board is legal | rule 4; seen in every warm-start campaign [R] | S | A test: a ramp from a warm start never returns fewer routes than the warm start |
| F9 | **Tell the user when two layers will not do.** Add the crossing count per connection and the via-site occupancy to the run report and to the layer-count advisor (D138), so a board like 032 (1,431 crossings for 108 connections, 18 open) is flagged for a third layer | crossings rank the open boards 1-9, 11 and 16 of 200 [R] | S | The advisor flags the boards with the most crossings, and none of the boards that were always clean |

**Order and gate.** F8 first (a correctness fix), then F1. F2 and F3 together are the core; F4-F7 are measured on top of them. The milestone's
gate: on the eleven boards, at the srj20-never recipe (6 arms, 1 h), at least 3 clean and at most 50 open connections in all (from 105).
On the full srj20 set at the standard budget, no board that was clean is lost. With the options off, `quick` and `mid` are byte-identical.
Tune on the boards numbered 1-100 (008, 032, 040, 064, 070, 088) and report on all eleven (doc 16 §1's held-out rule).

**F8 built (2026-11-17, doc 05 §84).** A warm start is scored under the board's rules before the ramp and returned if the run ends worse.
On srj20 sample040 the same lossy ramp went from 16 open (the old binary) to 2 (the warm start's count). The default route is unchanged
(`bench/records/m26`).

**F1, F2, F3 and F5 measured (2026-11-17).** No srj20 run had reserved a site: the breakout portfolio never sets the escape plan. Of the
420 dog-bone sites of the open balls, 12 are free; tracks take most of them (F.Cu 87 %, B.Cu 85 %), vias inside the package 26 % and vias
outside it 6 %, and no blocking via is another ball's own dog-bone via. From nothing on 152, 070 and 040 (3300 s, 16 variants), the control
left 7, 7 and 6 open. Hard reservations lost on every board (`--escape-plan` 8, 9, 9; `--escape-flow` 9, 12, 14), and so did guidance
(`--pin-via-pen 2` 8, 9, 9; the same over 1.5 mm 7, 8, 12; `--via-cost-mm 6` 7, 9, 14). Warm from the 2-open boards, every arm (escape plan,
flow, pin rescue, end game, via cost) ended at 2 open. F2 and F3 are dropped as specified; F5 as a dearer via is dropped. The records are in
`bench/records/m26`.

**F4, F6, F7 and F9 (2026-11-17).** F4: none of the 420 sites is blocked by vias alone. `--via-shove`, which moves a via with the tracks
that end at it, tried 427 moves on the three 2-open boards and kept none. F7 (`--order 4`, crossings first, and `--order-all`, doc 05
§85) and F6 (`--package-lanes`, doc 05 §86) were built as options. From nothing they left 7-13 and 7-16 open against the control's 6-7, so
both stay off. F9 (doc 05 §87) is adopted: every summary has `line_crossings`. At ≥ 11.5 crossings per connection on two layers, the
advice suggests more layers, which flags the eight hardest srj20 boards and none that has ever been routed clean. With the options off,
`quick` and `mid` are byte-identical.

**Outcome.** The gate is not met. Every way tried of imposing a designer's structure, hard or as a cost (reserved sites, a via-free band,
dearer vias, lanes, one order, layer directions in the srj20 record), left more open than the router's unconstrained portfolio at the same
budget. The open connections are lost to board-wide congestion of tracks, not to any one via or ordering choice. What helped on these boards
was budget and diversity: more variants in parallel, seeds, warm starts and the ramp. F8 keeps those gains, and F9 tells the user when two
layers are unlikely to do. The structure a designer imposes may still pay off as a complete fan-out, routed first and then kept, instead of
as a bias inside the negotiated search. That is a different milestone (a fan-out stage with its own rip-up rules), not built here. Measured afterwards as a fixed dog-bone fan-out written into the board before routing (`bench/records/m26/fanout`): 12-20 open
against the control's 6-7 on the same three boards, so a kept fan-out does not help either.

## 22. Group G: boards that never complete, by cause (2026-11-19, D194, M27)

Asked on 2026-11-19: some boards never reach 100 %; rules may be relaxed and compute spent; what is the cause and what can be done?
The work and its numbers are in doc 20 §1.1 and §2.8-§2.10 and in `bench/records/oracle-2026-11`. In short:

- **G1, the designer oracle (done).** The router is given the designer's finished layout with some nets removed. On ten boards it
  puts its own open nets back (search); on ten it cannot put back the designer's own nets (modelling).
- **G2, the rule fit (done, opt-in, D194).** `route --fit-rules` relaxes what the board's own copper already breaks: mask openings
  that already expose another net's pad, minimums, and with `--fit-rules-from` the class values of an earlier layout. 33 boards from
  nothing: 890 → 771 open and 3 → 6 complete; 734 and 8 with the designer's layout. Six boards complete for the first time.
- **G3, the chain measurement (done).** `tracemaker chains`: 141 of 261 open connections route on no board; of the 120 with
  blockers, 62 are kept out by one net and 41 close, 17 of them by routing the connection and its blockers together.
- **G4, a joint re-route as a router step (done, gate not met; D195, doc 20 §2.11).** Built into the repair stage
  (`--repair-select route|both`, `--repair-focus`, `--repair-variants`). After a 20 M run it closes 30 to 47 of 887 open connections and
  completes no board; three times the budget closes 159. Not a default step; used inside G7.
- **G5, escapes with no slack (open).** sizif's QFN supply pins leave only on the pad's centre line; the lattice misses it.
- **G6, an exact model for ball grids (open, doc 20 §2.10).** Chains close nothing on srj20's 152, 040 and 070.
- **G7, the fit in the ladder (done as an option; D196, D197, doc 20 §2.12 and §2.13).** `route --finish`: each rung routes only what
  is open, on top of the rung before: fitted rules with repair, then pad mask openings (`--finish-masks`), then layers
  (`--finish-layers`). On the 33 boards rung 2 takes 890 open to 597 and 7 complete; with layers 10 (Aleste 250 → 0); the best arm per
  board completes 16 of 33. Not in the default route.
- **G8, what the ladder leaves (open).** Pins walled in by an earlier rung's copper (d20: 129 open, layers change nothing); boards one
  or two short where a repair window lays the neighbour's track back the same way; the from-nothing order as a rung (PCIE, OtterPill);
  the focused repair on all 33 boards and the ladder on the 60 M run, which were stopped unfinished.


## 23. Group H: from parked parts to a finished module (2026-12-16, D201, M28)

The SOM-C1 benchmark ([mfiumara/pcb-routing-benchmark](https://github.com/mfiumara/pcb-routing-benchmark)) asks for a 33 × 31 mm
six-layer castellated module to be placed and routed from 78 parked footprints. KiCad judges it under the input rules: 0 unconnected,
0 errors, parity 0. The archive holds 28 agent submissions, and 23 pass. TraceMaker passed on 2026-12-16, but only after seven steps
outside the engine. On the archive's own scorer the board ranks near the bottom of the passing entries (`bench/records/som-c1-2026-12`):

| | TraceMaker | Winner | Passing entries |
|---|--:|--:|---|
| Vias (GND) | 351 (223) | 160 | 135–390 |
| Track mm | 983 | 733 | 733–1202 |
| Decap median / max mm | 7.29 / 21.2 | 1.88 / 12.8 | median 1.80–4.29 |
| RF track total mm | 71.6 | 10.8 | per arm 9–32 |
| Silkscreen warnings | 63 | 0 | mostly 0 |

### 23.1 What the evidence says

- **The placer fixes parts with a keepout.** `problem.cpp:637` fixes every footprint that owns a keepout zone, `--scratch` or not. The
  three U.FL connectors stayed 200+ mm off the board; the report counted `fixed_outside: 4` and the run still ended "legal". A
  workaround (strip the keepouts, place, put the placement back with pcbnew) was needed before anything else could be measured.
- **Placement quality is most of the gap.** The decap distance is worse than every passing entry. Its causes:
  - 12 ties were made. C22 (`MODEM_IO_1V8`) and C26 (`SIM1_VOUT`) are missed by `power_like_name`.
  - The tied caps on VIN and VDD_HOST_1V8 still end 5–21 mm away at the default weight.
  - `--decap-weight` is not a usable control. In full mode the median goes 6.6 → 5.8 → 8.6 → 3.4 → 3.5 mm over weights 10, 40, 80,
    150 and 300. Routable mode then undid weight 150's 3.4 mm to 6.4 mm and left 15 connections open.
- **The RF paths are 6–7× the winner's.** `rf_line=3` was detected, yet the connectors landed in three corners, far from their radios.
- **Soft-zone pads in an outer pour are only connected on paper.** The route counted 147/147. After KiCad's refill the F.Cu pour was 27
  islands, and two of them held a GND pad with no via (Q1.1, R66.2). Only a second, incremental `route --repair on` run on the refilled
  board closed them. The repair windows exist (G4) but do not run after the refill repair.
- **Stitching is a grid, not a fix.** `--stitch-vias planes` reached the stranded islands only at a 0.6 mm pitch: 223 GND vias, most of
  them not needed.
- **Thermal spokes.** With thermal reliefs on the F.Cu pour KiCad reported 54 `starved_thermal`, as the route skill warns. Solid pad
  connections avoided it.
- **RF class width.** HOST_RF and part of RF_MATCH1 were necked to 0.15 mm, below RF50's 0.199 mm (50 Ω).
- **No-via RF nets needed a hand-written rule.** The `.kicad_dru` was `disallow via` on `A.NetClass == 'RF50'`.
- **Seven steps outside the engine** took the board from parked parts to a finished module: outline, keep-in, planes, keepout
  workaround, place, route, repair pass. The agent entries did all of these with one agent.
- **No silkscreen handling.** 63 overlap warnings on reference designators.

This is one board, so every gate below is set on SOM-C1 and on a placement set the change was not tuned on.

### 23.2 Candidates, in the order to build them

| # | Feature | Evidence | Size | Gate |
|---|---|---|---|---|
| H1 | **Parts that own a keepout are movable.** In `--scratch` (and when the part lies outside the board) a footprint's own keepout zones move and rotate with it in the legality model and in the output. "Fixed outside the board" becomes an error in the report and the exit code, not a count | U.FL connectors left 200+ mm away [R] | S | SOM-C1 from scratch with no workaround: all 78 parts on the board, keepouts moved with their footprints (pcbnew reload equal to `apply_placement.py`'s result), KiCad 0 errors from placement. A test: a keepout-owning part in a pile is placed. A fixed part outside the outline exits non-zero |
| H2 | **Decoupling detection by pin type, not only net name.** A two-pad capacitor between GND and a net that reaches a `power_in`/`power_out` pin (schematic pin types; the board's `pintype`) is a decoupling cap of the nearest such IC. Names stay the fallback when the pin types are missing | C22 and C26 untied; scorer pairs 17, placer 12 [R] | S | SOM-C1: every capacitor the archive scorer pairs is tied. On the labelled PCBench subset (doc 15 §14): decoupling precision stays ≥ 0.95, recall up |
| H3 | **Ties that hold.** (a) An unplaced decap's tie goes to the nearest supply pin of its IC in the *current* placement, re-chosen during annealing, not fixed at the input pile. (b) A distance term (a hinge at the target distance, e.g. 1.5 mm pad to pin) replaces HPWL weight scaling, so the effect is monotonic. (c) Routable and ECO rounds may not move a tied cap further than the target: reject the move or count the excess in the score | weights 10-300 non-monotonic; routable undid 3.4 → 6.4 mm [R] | M | SOM-C1: decap median ≤ 3 mm and max ≤ 10 mm, completed by the M28 route. On the placement test set (`derived`): decap median not worse, routed connections at the same route budget not fewer |
| H4 | **RF placement and routing class.** An RF net (RF50 class pattern, or `rf_line` detection) pulls the connector, its matching parts and the radio pin into one chain at a weight that wins. When routed: no vias, outer layer only, class width (no neck-down; H8) and a reference plane beneath. One option, `--rf-nets auto|PATTERN`, replaces the hand-written `.kicad_dru` | RF 71.6 mm vs 10.8; hand-written rule [R] | M | SOM-C1: RF total ≤ 20 mm, 0 RF vias, every RF segment at 0.199 mm with ≥ 95 % of its centreline over In1 GND (the archive's measure) |
| H5 | **Pour islands are routing targets.** After the in-memory refill, a pour island that holds a pad of its net and reaches no other copper of the net is an open connection. The router either places a via in it (exact check) or routes the pad another way. The repair windows of D195 run after the refill repair as well. Then one `route` gives KiCad's count | 147/147 by the router, 2 open after refill; closed only by a second run [R] | M | SOM-C1: one `route` run gives 0 unconnected after KiCad's refill. On the plane tier: `unconnected_after_refill` not worse on any board, better in total |
| H6 | **Stitching where it is needed.** `--stitch-vias islands` places the fewest vias that tie each island of an outer pour to an inner plane of the same net (largest free site per island), then an optional sparse grid | 223 GND vias at 0.6 mm pitch [R] | S | SOM-C1: same 0 unconnected with ≤ 60 GND stitching vias (from 223); total vias ≤ 200 |
| H7 | **Thermal spokes in the legality model.** For a pad in a pour with thermal reliefs, keep at least `min_resolved_spokes` spoke corridors (width = bridge width, length = thermal gap + bridge) free of other nets' copper, as a soft cost first and a hard check where the pad has no other connection | 54 `starved_thermal` [R] | M | SOM-C1 with thermal reliefs on the F.Cu pour: 0 `starved_thermal`. Plane tier: no added `starved_thermal`, routed connections not fewer |
| H8 | **Class width for RF and impedance nets.** Nets whose class sets an impedance or matches `--rf-nets` are added to `--no-neck-nets` automatically | HOST_RF at 0.15 mm [R] | S | SOM-C1: all RF50 copper at 0.199 mm; `quick` byte-identical on boards with no such class |
| H9 | **A module recipe: `tracemaker build`.** One command from a parked board to a judged module: outline from a fixed edge footprint or given size; keep-in from castellations; planes from a stack-up preset (`--planes F:GND,In1:GND,B:GND`); place (H1-H4); route with the settings of this record (H5-H8); refill; KiCad DRC with `--schematic-parity`; report. Each step stays a separate command as well | seven steps by hand [R] | M | SOM-C1 passes from the archive's `input/` in one command within the brief's 3 h on this machine, deterministic with `--work` |
| H10 | **Silkscreen tidy pass.** After placement: move reference designators off pads and other text, or hide them where no place fits, within the courtyard's margin | 63 silk warnings [R] | S | SOM-C1: 0 `silk_overlap` and 0 `silk_over_copper`; no reference text removed without a note in the report |
| H11 | **Report the benchmark.** `bench/som_c1.py` runs H9 on the archive's input, judges with `verify.py`'s DRC and measures with the archive's `measure()`. It writes `bench/results/<run>/summary.json`, so the run shows on the progress site and the table above is regenerated | measure calibrated on the winner (160 / 733.4 / 1.88) [R] | S | Reproduces this record's table from one command; the winner's numbers within 0.1 % |

In this table, **[R]** refers to `bench/records/som-c1-2026-12`.

**Order and gate.** H1 first: it is a correctness fix, and nothing else can be measured without it. Then H5 and H6, which remove the
second pass and most of the vias. Then H2 and H3 (placement quality), H4 and H8 (RF), H7, H9, H10, with H11 alongside from the start.
The milestone's gate: SOM-C1 from the archive's input with one `tracemaker build` command passes the archive's KiCad check with
0 / 0 / 0, and the scorer shows decap median ≤ 3 mm, RF total ≤ 20 mm and ≤ 200 vias. That is inside the range of the passing agent
entries on every measure. With the options off, `quick` and `mid` are byte-identical, and the placement test set loses no routed
connection at the same budget. Report on SOM-C1 and on the placement set; tune only on SOM-C1. The first board is a tuning board, so
the gate also needs a second module-style board the work was not tuned on (to be chosen: a castellated or edge-pad module from
PCBench).

### 23.3 What was built and what it measured (2026-12-16, D202)

All eleven items exist; D202 names the options and their defaults, and `bench/records/m28` has the runs. The milestone gate is
**not met**: `tracemaker build` takes the archive's input to a judged board in one command, but no run passes KiCad's check.

| Item | Built as | On SOM-C1 |
|---|---|---|
| H1 | keepouts that allow footprints no longer fix a part; footprint zones move with it; a fixed part off the board makes the run fail | met: the U.FL connectors are placed, zones within 0 nm of pcbnew's move |
| H2 | `--netlist`, `--decap-pin-types`; a capacitor has two *terminals* (paste-only pads ignored) | met: 19 of 19 scorer caps tied (13 before) |
| H3 | `--decap-hold` (nearest supply pin now, hinge past `--decap-hold-mm`), `--decap-hold-standoff-mm` | median 1.58–3.08 mm (gate ≤ 3), max 11.2–14.4 (gate ≤ 10); these placements do not route |
| H4 | `--rf-nets auto\|patterns` in the placer (weight) and router (first, no vias, outer layers) | RF 33–47 mm (gate ≤ 20); weight is not the control (grids) |
| H5 | `--island-repair`, opt-in | met in r2 (21 → 5 → 0 in one run); on the tight placements the pockets cannot be reached |
| H6 | `--stitch-vias islands` with rejection counts in the log | 10–22 GND vias (gate ≤ 60); ties no pocket at U5: every site is blocked below |
| H7 | `--thermal-lanes`: spoke corridors as rule areas closed to other nets | not met: 16 `starved_thermal` with or without lanes, 7 more open, 5× the time; 14 of the 16 are castellated J20 pads whose edge spokes reach no fill, which the engine's own check misses |
| H8 | with `--rf-nets`: no neck-down | met: all RF copper 0.199 mm |
| H9 | `tracemaker build` (setup, place, route, silk, DRC as child commands; `build.json`) | runs end to end in 15–30 min; 7–16 open |
| H10 | `tracemaker silk` | 61 → 0 on r2; 1–4 left on the build runs, all footprint outlines 0.005–0.09 mm too close (placement spacing) |
| H11 | `bench/som_c1.py`, `bench/som_c1_measure.py` | reproduces the archive's judge and scorer |

Two options were added that the plan did not have. **`tracemaker-place --route-planes`** makes the placer's route check route
with the board's pours refilled and soft, as the route does: without it a scratch placement was checked with every GND pad
as a track (315 connections where the route has 147), and the check ranked first the placements the route could not finish.
**`tracemaker route --pour-after LAYERS`** hides a pour from the routing pass, so pads there take their own via to a plane:
on SOM-C1 it removes every cut-off F.Cu pocket, at the price of a via per GND pad (226 vias).

For thermal reliefs the measurement points elsewhere than the plan: the starved pads on SOM-C1 are castellated edge pads, not
pads whose spokes other nets cut, and the engine's starved-thermal check does not see them. The next step there is that
parity gap (spokes clipped by the board-edge clearance), and solid connections for edge pads; `--thermal-lanes` stays opt-in.

What is left is placement. Every open connection of the one-command runs is at U5: the caps held at 1.6–3 mm and the crystal
leave its signals no way out, while the placement that routes has its caps 6.6 mm away. The next step is an escape-aware
placement around dense ICs (a channel per pin row, reserved before the caps are held), not a weight; and for RF, a
constructive step that seats each connector at its radio pin before annealing, since the annealer's result varies by up to
18 mm between seeds of one setting.
