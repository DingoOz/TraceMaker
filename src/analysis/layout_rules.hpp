// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Unified 11-rule PCB layout audit (issues #101-#111, `11_pcb_layout_rules_to_never_break.md`).
// Read-only audit checking:
//   1  Plane splits & return-path detours (#101)
//   2  Decoupling capacitor proximity & GND via closeness (#102)
//   3  Antenna / RF copper keep-out enforcement (#103)
//   4  Power trace width & via current capacity (#104)
//   5  Differential pair coupling, skew, and zero-stub integrity (#105)
//   6  Switching regulator hot-loop area & layer changes (#106)
//   7  Ground stitching via coverage (#107)
//   8  High-speed trace board-edge setback (4-5H rule) (#108)
//   9  Exposed thermal pad via arrays (#109)
//   10 Test-point coverage on power, debug, buses, and leadless packages (#110)
//   11 Non-thermal via-in-pad (VIPPO) fab cost impact (#111)
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "geom/point.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::analysis {

struct LayoutAuditOptions {
  double decap_max_pin_mm = 5.0;          // Rule 2: max distance from decap power pad to active IC pad
  double decap_max_gnd_via_mm = 2.5;      // Rule 2: max distance from decap GND pad to GND via/THT pad
  double min_power_width_mm = 0.4;        // Rule 4: minimum power width when no per-net current is given
  double via_current_a = 1.0;             // Rule 4: rated current per via (A)
  std::map<model::NetId, double> net_currents;  // Rule 4: optional per-net current (A) for IPC-2221 sizing & via checks
  double diff_min_coupled_share = 0.80;   // Rule 5: minimum fraction of pair length coupled
  double diff_max_skew_mm = 0.5;          // Rule 5: maximum intra-pair skew (mm)
  double diff_return_via_max_mm = 5.08;   // Rule 5: max distance from diff-pair via to GND return via (TI SPRAAR7J 200 mil)
  double hot_loop_max_area_mm2 = 100.0;   // Rule 6: max IC+L+Cin hot-loop bounding area
  double max_stitch_pitch_mm = 15.0;      // Rule 7: max average perimeter spacing between GND stitching vias
  double hs_edge_setback_mm = 1.0;        // Rule 8: floor edge setback when stackup 5H is absent
  Coord thermal_pad_min_size = 1'500'000; // Rule 9: minimum SMD pad W and H to treat as exposed thermal pad (1.5 mm)
  int thermal_min_vias = 2;               // Rule 9: minimum thermal vias required per exposed thermal pad
  bool check_plane_splits = true;         // Rule 1: run return-path split/detour audit on signal nets
};

struct LayoutFinding {
  int rule_number = 0;       // 1..11
  std::string rule_name;
  std::string severity;      // "error" or "warning"
  std::string target;        // net name or footprint reference
  std::string message;
  geom::Point pos{};
  bool has_pos = false;
};

struct LayoutAuditReport {
  std::vector<LayoutFinding> findings;
  std::map<int, int> counts_by_rule;
  int test_point_nets_checked = 0;
  int test_point_nets_covered = 0;
  int vippo_count = 0;
  int thermal_pads_found = 0;
  int thermal_pads_with_vias = 0;
};

// Audits `board` against all 11 PCB layout rules. Deterministic.
LayoutAuditReport audit_layout_rules(const model::Board& board, const model::DesignRules& rules,
                                     const LayoutAuditOptions& opt = {});

// Serializes `rep` as JSON.
nlohmann::json layout_audit_json(const LayoutAuditReport& rep);

}  // namespace tmk::analysis
