// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Pre-route Pin & Gate Swapping (ratsnest untangling):
// Swaps electrically equivalent pins within declared swap groups (e.g. FPGA I/O bank, MCU GPIO, resistor
// arrays, connectors) or symmetric two-pin non-polarized passives to minimize ratsnest crossings and total
// MST wirelength before detailed routing. Swaps are deterministic, never touch pads that already have fixed
// pre-routed copper, and produce a structured back-annotation list for schematic sync.
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "model/board.hpp"

namespace tmk::passes {

struct SwapGroup {
  std::string footprint_ref;             // e.g. "U1", "RN1"
  std::vector<std::string> pad_numbers;  // swappable pad numbers on that footprint
  std::string source;                    // "option", "file", or "auto"
};

struct PinSwapOptions {
  std::vector<SwapGroup> groups;
  bool auto_passives = false;            // automatically allow 2-pin non-polarized R/C/L/FB pin flips
  int max_passes = 8;                    // maximum 2-opt sweeps over all groups
};

struct PinSwap {
  int footprint = -1;
  std::string reference;
  int pad_a = -1, pad_b = -1;            // board pad indices whose nets were exchanged
  std::string pad_num_a, pad_num_b;
  model::NetId old_net_a = 0, old_net_b = 0;  // before swap (after swap: pad_a has old_net_b, pad_b has old_net_a)
  std::string net_name_a, net_name_b;    // names of old_net_a, old_net_b
};

struct PinSwapResult {
  std::vector<PinSwap> swaps;            // individual swaps applied in order
  // Final per-pad net assignments that differ from the input board: (pad_index, final_net_id).
  std::vector<std::pair<int, model::NetId>> pad_updates;
  long crossings_before = 0, crossings_after = 0;
  double wirelength_before_mm = 0, wirelength_after_mm = 0;
  int groups_considered = 0;
  std::vector<std::string> warnings;
};

// Parses a CLI spec "REF:P1,P2,P3" into a SwapGroup. Throws std::runtime_error on bad syntax.
SwapGroup parse_swap_group_spec(const std::string& spec);

// Parses a JSON or CSV swap-groups file:
//   JSON: [{"ref": "U1", "pads": ["1", "2", "3", "4"]}, ...]
//   CSV:  U1,1,2,3,4   (lines starting with '#' or empty lines ignored)
std::vector<SwapGroup> parse_swap_groups_file(const std::string& path);

// Detects two-pin non-polarized passives (R*, C* without polarity markers, L*, FB*) whose two electrical pads
// sit on distinct non-zero nets and are safe to flip.
std::vector<SwapGroup> detect_swappable_passives(const model::Board& board);

// Optimizes pin assignments in place on `board` (mutating `board.pads[p].net`) to reduce ratsnest crossings
// and MST wirelength. Deterministic.
PinSwapResult optimize_pin_swaps(model::Board& board, const PinSwapOptions& opt);

// Serializes the swap report for schematic back-annotation (JSON).
nlohmann::json pin_swaps_json(const model::Board& board, const PinSwapResult& res);

}  // namespace tmk::passes
