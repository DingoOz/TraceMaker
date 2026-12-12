// SPDX-License-Identifier: GPL-3.0-or-later
#include "drc/fab_presets.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace tmk::drc {
namespace {

bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

}  // namespace

const std::vector<FabPreset>& all_fab_presets() {
  static const std::vector<FabPreset> kPresets = {
      {"jlcpcb-2l", "JLCPCB 2-Layer Standard", "Standard 2-layer capability (5 mil trace/space, 0.30 mm drill)",
       2, 127'000, 127'000, 500'000, 300'000, 100'000, 254'000, 300'000},
      {"jlcpcb-4l", "JLCPCB 4/6-Layer Standard", "Standard multilayer capability (3.5 mil trace/space, 0.30 mm drill)",
       4, 90'000, 90'000, 450'000, 300'000, 75'000, 254'000, 300'000},
      {"jlcpcb-adv", "JLCPCB Precision / HDI", "Precision multilayer capability (3.5 mil trace/space, 0.20 mm drill)",
       4, 90'000, 90'000, 350'000, 200'000, 75'000, 200'000, 250'000},
      {"pcbway-std", "PCBWay Standard", "Standard 2+ layer capability (6 mil trace/space, 0.30 mm drill)",
       2, 150'000, 150'000, 600'000, 300'000, 125'000, 254'000, 300'000},
      {"pcbway-adv", "PCBWay Advanced", "Advanced capability (4 mil trace/space, 0.20 mm drill)",
       2, 100'000, 100'000, 450'000, 200'000, 100'000, 200'000, 250'000},
      {"oshpark-2l", "OSH Park 2-Layer", "OSH Park 2-layer FR4 (6 mil trace/space, 10 mil drill, 15 mil edge)",
       2, 152'400, 152'400, 508'000, 254'000, 127'000, 254'000, 381'000},
      {"oshpark-4l", "OSH Park 4-Layer", "OSH Park 4-layer FR4 (5 mil trace/space, 10 mil drill, 15 mil edge)",
       4, 127'000, 127'000, 457'200, 254'000, 101'600, 254'000, 381'000},
      {"eurocircuits-6c", "Eurocircuits Class 6C", "Eurocircuits Pattern Class 6C (0.15 mm track/gap, 0.25 mm drill)",
       2, 150'000, 150'000, 500'000, 250'000, 125'000, 250'000, 250'000},
  };
  return kPresets;
}

const FabPreset* find_fab_preset(std::string_view id) {
  for (const auto& p : all_fab_presets()) {
    if (iequals(p.id, id)) return &p;
  }
  return nullptr;
}

model::DesignRules apply_fab_preset(const model::DesignRules& base, const FabPreset& preset) {
  model::DesignRules r = base;
  auto raise = [](Coord& dst, Coord floor_val) { dst = std::max(dst, floor_val); };
  raise(r.minimums.track_width, preset.min_track_width);
  raise(r.minimums.clearance, preset.min_clearance);
  raise(r.minimums.via_diameter, preset.min_via_diameter);
  raise(r.minimums.through_hole_diameter, preset.min_via_drill);
  raise(r.minimums.via_annular_width, preset.min_annular_width);
  raise(r.minimums.hole_clearance, preset.min_hole_clearance);
  raise(r.minimums.copper_edge_clearance, preset.min_edge_clearance);

  for (auto& nc : r.classes) {
    raise(nc.track_width, preset.min_track_width);
    raise(nc.clearance, preset.min_clearance);
    raise(nc.via_diameter, preset.min_via_diameter);
    raise(nc.via_drill, preset.min_via_drill);
  }
  return r;
}

FabDfmReport check_fab_dfm(const model::Board& board, const model::DesignRules& base_rules, const FabPreset& preset) {
  FabDfmReport rep;
  rep.preset_id = preset.id;
  const model::DesignRules dfm_rules = apply_fab_preset(base_rules, preset);
  DrcOptions opt;
  opt.dangling = false;
  rep.drc = run_drc(board, dfm_rules, opt);
  rep.violations = static_cast<int>(rep.drc.violations.size());
  rep.unconnected = static_cast<int>(rep.drc.unconnected.size());
  rep.by_type = rep.drc.counts();
  return rep;
}

nlohmann::json fab_dfm_json(const FabDfmReport& rep, const FabPreset& preset) {
  nlohmann::json viols = nlohmann::json::array();
  for (const auto& v : rep.drc.violations) {
    viols.push_back({
        {"type", v.type},
        {"severity", v.severity},
        {"description", v.description},
        {"actual_mm", v.actual >= 0 ? nm_to_mm(v.actual) : -1.0},
        {"required_mm", v.required >= 0 ? nm_to_mm(v.required) : -1.0},
    });
  }
  return {
      {"preset",
       {{"id", preset.id},
        {"name", preset.name},
        {"description", preset.description},
        {"min_track_mm", nm_to_mm(preset.min_track_width)},
        {"min_clearance_mm", nm_to_mm(preset.min_clearance)},
        {"min_via_mm", nm_to_mm(preset.min_via_diameter)},
        {"min_drill_mm", nm_to_mm(preset.min_via_drill)},
        {"min_annular_mm", nm_to_mm(preset.min_annular_width)},
        {"min_hole_clearance_mm", nm_to_mm(preset.min_hole_clearance)},
        {"min_edge_mm", nm_to_mm(preset.min_edge_clearance)}}},
      {"pass", rep.violations == 0},
      {"violations_count", rep.violations},
      {"unconnected_count", rep.unconnected},
      {"counts_by_type", rep.by_type},
      {"violations", std::move(viols)},
  };
}

}  // namespace tmk::drc
