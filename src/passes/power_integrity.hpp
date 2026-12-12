// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Current-aware power integrity: IPC-2221 trace width sizing from per-net current specs and
// DRC-checked parallel via-array augmentation at high-current layer transitions.
#include <map>
#include <string>
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::passes {

struct NetCurrentSpec {
  std::string pattern;
  double amps = 0.0;
};

// Parses "PATTERN=AMPS" (e.g. "+5V=3.0"). Throws std::invalid_argument on malformed input or amps <= 0.
NetCurrentSpec parse_net_current_spec(const std::string& spec);

// IPC-2221 Section 6.2 trace width in nanometres for `current_a` Amps, `copper_oz` weight (1 oz = 35 um),
// `temp_rise_c` deg C, and outer vs internal copper layer.
Coord ipc2221_trace_width(double current_a, double copper_oz = 1.0, double temp_rise_c = 10.0, bool internal_layer = false);

// Copper weight in oz/ft^2 for `copper_layer` from `board.stackup` (35 um -> 1.0 oz), or 1.0 when unknown.
double board_copper_oz(const model::Board& board, int copper_layer = 0);

struct PowerViaOptions {
  double via_current_a = 1.0;        // rated current per via (A)
  int max_vias_per_site = 6;         // cap on parallel vias per transition cluster
  Coord cluster_radius = 2'000'000;  // vias within this distance count as one transition site (2.0 mm)
  Coord search_radius = 2'500'000;   // max offset from anchor via when placing parallel vias (2.5 mm)
  bool soft_zones = false;           // as RouterOptions::soft_zones
};

struct PowerViaResult {
  int sites_checked = 0;
  int sites_augmented = 0;
  int vias_added = 0;
  int stubs_added = 0;
  int sites_short = 0;  // clusters that could not fit the full required via count
};

// Augments high-current net layer transitions with parallel DRC-clean vias and connecting stubs.
PowerViaResult add_power_via_arrays(const model::Board& board, const model::DesignRules& rules,
                                    const std::map<model::NetId, double>& net_currents,
                                    std::vector<model::Track>& tracks, std::vector<model::Via>& vias,
                                    const PowerViaOptions& opt = {});

}  // namespace tmk::passes
