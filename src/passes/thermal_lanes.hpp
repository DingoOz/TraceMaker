// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Thermal spoke corridors (doc 18 §23 H7, D202). KiCad's starved_thermal fails a pad in a thermal-relief pour whose spokes
// reach the pour fewer times than min_resolved_spokes; the router does not model spokes, so a track of another net laid
// across a spoke's path starves it. Before routing, each such pad keeps min_resolved_spokes of its spoke corridors (those
// with the most room) as rule areas that other nets' tracks and vias may not enter. They live only in the router's working
// copy of the rules (RouterOptions::extra_zones / extra_rules), never in the written board.
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::passes {

// The corridors kept free, as rule areas and the rules that close them to other nets.
struct ThermalLanes {
  std::vector<model::Zone> zones;         // rule areas named tm_thermal_lane_<net>, one per corridor piece
  std::vector<model::CustomRule> rules;   // per net: other nets' tracks and vias may not intersect its corridors
  int pads = 0;                           // pads in a thermal-relief pour of their net, per layer
  int corridors = 0;                      // corridors kept, over all pads
  int per_pad = 0;                        // corridors kept per pad (the board's min_resolved_spokes, at least 1)
};

// The corridor of a spoke is the spoke grown by the zone's minimum width and the clearance, less other nets' pads with
// their clearance; corridors are ranked by the area left and the first min_resolved_spokes are kept (ties: spoke order).
ThermalLanes thermal_lanes(const model::Board& board, const model::DesignRules& rules);

}  // namespace tmk::passes
