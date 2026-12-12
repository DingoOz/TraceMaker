// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Post-route via reduction, jog straightening, and channel-centering glossing pass.
// Every geometric edit is checked against the router's exact obstacle model (`route::Obstacles`),
// bounded by a work budget, deterministic, and never touches locked copper or skipped nets
// (e.g. coupled differential pairs / length-tuned nets).
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::passes {

struct GlossOptions {
  bool reduce_vias = true;          // eliminate redundant via pairs and THT-pad vias by layer pushing
  bool straighten = true;           // merge collinear segments and shortcut octilinear 2-segment jogs
  bool center_tracks = true;        // shift axis-aligned segments laterally toward the center of their channel
  Coord max_center_shift = 500'000; // max lateral probe distance per side for channel centering (0.5 mm)
  Coord min_center_shift = 25'000;  // minimum shift worth applying (25 um)
  long work_limit = 2'000'000;      // max exact checks (rule 5)
  bool soft_zones = false;          // as RouterOptions::soft_zones
  std::vector<model::NetId> skip_nets;  // nets left untouched (diff pairs, delay/length-tuned nets)
};

struct GlossResult {
  int vias_removed = 0;       // redundant vias eliminated
  int tracks_moved_layer = 0; // tracks pushed onto an adjacent layer during via elimination
  int segments_merged = 0;    // collinear segments merged
  int jogs_straightened = 0;  // 2-segment jogs replaced by a single octilinear segment
  int tracks_centered = 0;    // axis-aligned segments shifted toward channel center
  long checks = 0;            // exact checks performed
  bool out_of_work = false;
};

// Runs the glossing pass in place on `tracks` and `vias` (the run's new copper; `board` is the board
// before the new copper was added). Returns metrics of what was improved.
GlossResult gloss_routes(const model::Board& board, const model::DesignRules& rules, std::vector<model::Track>& tracks,
                         std::vector<model::Via>& vias, const GlossOptions& opt);

}  // namespace tmk::passes
