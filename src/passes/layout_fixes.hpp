// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Automated DRC-checked layout passes for PCB rules #2, #7, and #9 (issues #102, #107, #109):
//   - Rule 2 (#102): Decoupling capacitor pad-adjacent GND vias (`add_decap_gnd_vias`)
//   - Rule 7 (#107): Board-edge ground stitching via fence (`add_edge_via_fence`)
//   - Rule 9 (#109): Exposed thermal pad via arrays (`add_thermal_via_arrays`)
#include <string>
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::passes {

struct DecapViaOptions {
  Coord max_offset = 1'500'000;  // max search radius around decoupling cap GND pad (1.5 mm)
  Coord served_radius = 2'000'000;  // skip if a GND via/THT pad already exists within this distance (2.0 mm)
  bool soft_zones = false;
};

struct DecapViaResult {
  int decaps_found = 0;
  int already_served = 0;
  int vias_added = 0;
  int stubs_added = 0;
};

// Places DRC-clean GND vias + connecting stubs adjacent to 2-pin decoupling capacitor GND pads.
DecapViaResult add_decap_gnd_vias(const model::Board& board, const model::DesignRules& rules,
                                  std::vector<model::Track>& tracks, std::vector<model::Via>& vias,
                                  const DecapViaOptions& opt = {});

struct EdgeFenceOptions {
  std::string net_name = "GND";  // fallback: any ground-like net on the board if exact name not found
  Coord setback = 1'000'000;     // inward offset from Edge.Cuts (1.0 mm)
  Coord pitch = 5'000'000;       // spacing between fence vias along the perimeter (5.0 mm)
  bool soft_zones = false;
};

struct EdgeFenceResult {
  int sites_tried = 0;
  int vias_added = 0;
  int skipped_drc = 0;
  int skipped_keepout = 0;
};

// Places a DRC-clean ground stitching via fence along the board perimeter (skipping antenna/keep-out rule areas).
EdgeFenceResult add_edge_via_fence(const model::Board& board, const model::DesignRules& rules,
                                   const std::vector<model::Track>& tracks, std::vector<model::Via>& vias,
                                   const EdgeFenceOptions& opt = {});

struct ThermalViaOptions {
  Coord pad_min_size = 1'500'000;  // minimum SMD pad W and H to treat as exposed thermal pad (1.5 mm)
  Coord via_size = 600'000;        // thermal via outer diameter (0.60 mm)
  Coord via_drill = 300'000;       // thermal via drill diameter (0.30 mm)
  Coord pitch = 1'000'000;         // grid spacing inside the pad (1.0 mm)
  Coord edge_margin = 350'000;     // keep via center at least this far inside pad edges (0.35 mm)
  int min_existing_vias = 2;       // only augment thermal pads that currently have fewer than this many vias
  bool soft_zones = false;
};

struct ThermalViaResult {
  int pads_found = 0;
  int pads_augmented = 0;
  int vias_added = 0;
};

// Populates a DRC-clean grid of thermal vias inside exposed thermal pads that lack sufficient vias.
ThermalViaResult add_thermal_via_arrays(const model::Board& board, const model::DesignRules& rules,
                                        const std::vector<model::Track>& tracks, std::vector<model::Via>& vias,
                                        const ThermalViaOptions& opt = {});

}  // namespace tmk::passes
