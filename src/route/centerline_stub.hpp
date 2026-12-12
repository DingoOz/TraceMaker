// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Off-lattice pad-centerline escape stubs (doc 18 §22 G5):
// Fine-pitch QFN/TSSOP/LQFP SMD pads with zero lateral slack can only exit strictly along the pad's
// exact centerline, which a global routing lattice may miss. This pass identifies tight SMD pads
// whose exact outward centerline is DRC-legal while an off-center lattice step is blocked, and
// generates short exact centerline escape stubs out to open space where the lattice router can
// connect cleanly. Every stub is verified by `route::Obstacles` (exact DRC).
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::route {

struct CenterlineStubOptions {
  Coord pitch = 80'000;            // routing lattice pitch used to detect tight pads (default 0.08 mm)
  Coord min_stub_len = 250'000;    // minimum outward reach beyond pad center (0.25 mm)
  Coord max_stub_len = 1'500'000;  // maximum outward reach beyond pad center (1.5 mm)
  Coord step_len = 100'000;        // step size when extending past the pad row (0.1 mm)
  bool only_tight_pads = true;     // only emit stubs for pads where +/- pitch/2 off-center is blocked
  bool soft_zones = false;         // as RouterOptions::soft_zones
};

struct CenterlineStubResult {
  std::vector<model::Track> stubs;
  int pads_checked = 0;
  int tight_pads = 0;
  int stubs_placed = 0;
};

// Generates DRC-clean exact centerline escape stubs for tight SMD pads on `board`.
CenterlineStubResult plan_centerline_stubs(const model::Board& board, const model::DesignRules& rules,
                                           const CenterlineStubOptions& opt);

}  // namespace tmk::route
