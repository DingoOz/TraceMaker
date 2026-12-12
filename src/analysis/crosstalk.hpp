// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Parallel-run / 3W crosstalk geometric audit (doc 18 §4 B4):
// Scans all routed tracks per layer for non-coupled net pairs running nearly parallel closer than
// `spacing_widths * max(w1, w2)` (default 3W) for longer than `max_parallel_length`.
// Read-only audit; coupled differential pair partners are excluded when `skip_diff_pairs` is true.
#include <vector>

#include <nlohmann/json.hpp>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::analysis {

struct CrosstalkOptions {
  double spacing_widths = 3.0;         // minimum edge-to-edge clearance in units of the wider track (3W rule)
  Coord min_gap = 0;                   // optional floor on edge-to-edge gap (nm)
  Coord max_parallel_length = 5'000'000;  // flag accumulated parallel runs longer than this (default 5.0 mm)
  double max_angle_deg = 5.0;          // segments within this angle are treated as parallel
  bool skip_diff_pairs = true;         // exclude coupled P/N partners
};

struct CrosstalkFinding {
  model::NetId net_a = 0;
  model::NetId net_b = 0;
  int layer = -1;
  Coord parallel_length = 0;  // total accumulated parallel length closer than threshold_gap (nm)
  Coord min_edge_gap = 0;     // closest edge-to-edge spacing observed in this parallel run (nm)
  Coord threshold_gap = 0;    // required spacing for the worst segment pair (nm)
  geom::Point worst_a{};      // midpoint on net_a at closest approach
  geom::Point worst_b{};      // midpoint on net_b at closest approach
};

struct CrosstalkReport {
  std::vector<CrosstalkFinding> findings;
  int pairs_checked = 0;
};

// Audits `board.tracks` plus any `extra_tracks` for 3W parallel-run violations. Deterministic.
CrosstalkReport audit_crosstalk(const model::Board& board, const model::DesignRules& rules,
                                const std::vector<model::Track>& extra_tracks = {}, const CrosstalkOptions& opt = {});

// Serializes the crosstalk report as JSON.
nlohmann::json crosstalk_json(const model::Board& board, const CrosstalkReport& report);

}  // namespace tmk::analysis
