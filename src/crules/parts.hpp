// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Deterministic per-part library compiled from official KiCad symbol/footprint libraries and curated datasheet limits
// (docs/part_library.yaml -> scripts/parts_library.py -> src/crules/parts_library.json, embedded at build time).
//
// Zero network calls, zero AI: every record carries exact KiCad pinouts (number, name, electrical type), datasheet
// URL, embedded footprint keep-out polygons (in footprint-local mm), exposed thermal pad geometry, and verified
// datasheet electrical/layout limits. Used by clients offline to:
//   - enrich footprints missing pad pinfunction (e.g. KiCad 5 boards) with exact KiCad pin names/types;
//   - transform footprint-local datasheet/KiCad keep-out polygons into board-coordinate rule areas;
//   - inspect per-part datasheet limits and rule overrides (`tracemaker parts`, `tracemaker rules`).
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "crules/engine.hpp"
#include "model/board.hpp"

namespace tmk::crules {

struct PartPin {
  std::string number;
  std::string name;
  std::string type;  // KiCad electrical type: power_in, power_out, input, output, bidirectional, passive, ...
};

struct PartKeepout {
  std::string name;
  std::string source;
  std::string layers;  // "all", "same", "adjacent", "same_adjacent"
  bool tracks = false;
  bool vias = false;
  bool pads = false;
  bool pour = false;
  bool footprints = false;
  std::vector<std::pair<double, double>> polygon_mm;  // footprint-local mm (KiCad y-down frame)
};

struct PartExposedPad {
  std::string pad;
  double w_mm = 0;
  double h_mm = 0;
  int embedded_vias = 0;
  double via_drill_mm = 0;
};

struct PartThermalVias {
  int count_min = 0;
  double drill_mm = 0;
  double pitch_mm = 0;
};

struct PartLimits {
  std::string citation;
  std::optional<double> supply_v_min;
  std::optional<double> supply_v_max;
  std::optional<double> max_current_a;
  std::optional<double> max_voltage_v;
  std::optional<PartThermalVias> thermal_vias;
  std::map<std::string, nlohmann::ordered_json> rule_overrides;
};

struct PartSpec {
  std::string id;
  std::string category;
  std::string kicad_symbol;
  std::string kicad_footprint;
  std::string datasheet_url;
  std::string description;
  std::string keywords;
  std::vector<std::string> match_value;
  std::vector<std::string> match_lib_id;
  std::vector<PartPin> pins;
  int pad_count = 0;
  std::optional<PartExposedPad> exposed_pad;
  std::vector<PartKeepout> keepouts;
  PartLimits limits;

  const PartPin* pin(std::string_view number) const;
};

struct PartLibrary {
  int version = 1;
  std::string symbols_repo;
  std::string symbols_commit;
  std::string footprints_repo;
  std::string footprints_commit;
  std::vector<PartSpec> parts;  // file order: deterministic

  // Precomputed lookup indices (built once by parse_part_library for O(1) exact matching across 8,000+ parts).
  struct WildcardRule {
    std::string pattern_lo;
    std::string pattern_raw;
    int part_idx = -1;
    int lit_len = 0;
  };
  std::unordered_map<std::string, int> by_id_lo;
  std::unordered_map<std::string, int> by_exact_val_lo;
  std::vector<WildcardRule> value_wildcards;
  std::vector<WildcardRule> lib_id_wildcards;

  const PartSpec* find(std::string_view id) const;
};

// Strict parser & built-in compiled library (throws std::runtime_error on malformed data).
PartLibrary parse_part_library(std::string_view json_text, const std::string& source = "part library");
PartLibrary load_part_library_file(const std::string& path);
const PartLibrary& builtin_part_library();
std::string_view builtin_part_library_json();

struct PartMatch {
  int footprint = -1;            // index into Board::footprints
  const PartSpec* part = nullptr;
  std::string matched_by;        // e.g. "mpn:ESP32-WROOM-32", "value:ESP32-WROOM-32*", "lib_id:*ESP32-WROOM-32*"
  int pads_with_pin_name = 0;    // pads already carrying pinfunction
  int pins_enriched = 0;         // pads whose empty pinfunction was filled from the KiCad pinout
};

// Deterministic match for one footprint (MPN property > value > lib_id, longest literal pattern, then library order).
const PartSpec* match_part(const PartLibrary& lib, const model::Footprint& fp, std::string* matched_by = nullptr);

// Match all footprints on `b` in natural reference order.
std::vector<PartMatch> match_board_parts(const model::Board& b, const PartLibrary& lib);

// Return a copy of `b` where matched footprints' pads with empty pinfunction/pintype are filled from the KiCad pinout.
// Leaves already-annotated pads untouched; pure and deterministic.
model::Board enrich_board_pins(const model::Board& b, const PartLibrary& lib, std::vector<PartMatch>* matches = nullptr);

// Transform footprint-local KiCad/datasheet keep-out polygons of every matched part into board-coordinate rule areas
// (named "tmk:PART:<part_id>:<ref>"). Respects footprint position, rotation (KiCad CCW y-down) and back-side mirroring.
std::vector<GeneratedKeepout> generate_part_keepouts(const model::Board& b, const PartLibrary& lib);

// Human-readable & JSON reports (`tracemaker parts`).
std::string part_library_list_text(const PartLibrary& lib);
std::string part_detail_text(const PartSpec& p);
std::string part_matches_text(const model::Board& b, const PartLibrary& lib, const std::vector<PartMatch>& matches,
                              const std::vector<GeneratedKeepout>& keepouts);
nlohmann::json part_matches_json(const model::Board& b, const PartLibrary& lib, const std::vector<PartMatch>& matches,
                                 const std::vector<GeneratedKeepout>& keepouts);

}  // namespace tmk::crules
