// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Built-in fab-house DFM capability presets (JLCPCB, PCBWay, OSH Park, Eurocircuits) for
// applying conservative manufacturing floors to routing rules or auditing boards with `tracemaker dfm`.
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::drc {

struct FabPreset {
  std::string id;
  std::string name;
  std::string description;
  int layers_min = 2;
  Coord min_track_width = 0;
  Coord min_clearance = 0;
  Coord min_via_diameter = 0;
  Coord min_via_drill = 0;
  Coord min_annular_width = 0;
  Coord min_hole_clearance = 0;
  Coord min_edge_clearance = 0;
};

struct FabDfmReport {
  std::string preset_id;
  int violations = 0;
  int unconnected = 0;
  std::map<std::string, int> by_type;
  DrcReport drc;
};

// All built-in fab presets in deterministic order.
const std::vector<FabPreset>& all_fab_presets();

// Case-insensitive lookup by preset ID (returns nullptr if unknown).
const FabPreset* find_fab_preset(std::string_view id);

// Raises `base`'s minimums and net classes to at least `preset`'s capability floors (never relaxes stricter rules).
model::DesignRules apply_fab_preset(const model::DesignRules& base, const FabPreset& preset);

// Runs TraceMaker's DRC on `board` after applying `preset` to `base_rules`.
FabDfmReport check_fab_dfm(const model::Board& board, const model::DesignRules& base_rules, const FabPreset& preset);

// Serializes `rep` and `preset` as JSON.
nlohmann::json fab_dfm_json(const FabDfmReport& rep, const FabPreset& preset);

}  // namespace tmk::drc
