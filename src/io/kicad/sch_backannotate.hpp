// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Lossless KiCad schematic (.kicad_sch) back-annotation for pre-route pin swaps.
// Reads a `--swap-report` JSON file (or explicit swap entries) and updates matching KiCad 6-10
// `.kicad_sch` files in place using tmk::sexpr::Document, keeping untouched text byte-identical:
//   - Multi-pin symbols whose swapped pins connect to unambiguous net labels (directly or via
//     non-branching wire stubs): swaps the label text in place.
//   - Two-pin symmetric passives (pins at opposite offsets around the symbol origin): rotates
//     the symbol by 180 degrees in place so wires stay attached without moving.
//   - Ambiguous or directly wired multi-pin nets: skipped cleanly with an explanation.
#include <string>
#include <vector>

namespace tmk::io::kicad {

struct SchSwapEntry {
  std::string reference;  // e.g. "U1", "R3"
  std::string pad_a;      // e.g. "1"
  std::string pad_b;      // e.g. "2"
  std::string net_a;      // net originally on pad_a (optional; used for disambiguation)
  std::string net_b;      // net originally on pad_b (optional; used for disambiguation)
};

struct SchBackAnnotateResult {
  int applied_label_swaps = 0;
  int applied_passive_flips = 0;
  std::vector<std::string> applied;
  std::vector<std::string> skipped;
  std::vector<std::string> modified_files;
};

// Reads the `swaps` array from a JSON file emitted by `tracemaker route --swap-report`.
std::vector<SchSwapEntry> read_swap_report(const std::string& json_path);

// Applies `swaps` across one or more KiCad `.kicad_sch` files. When `dry_run` is true, computes
// the result without modifying any file on disk.
SchBackAnnotateResult backannotate_schematics(const std::vector<std::string>& sch_paths,
                                              const std::vector<SchSwapEntry>& swaps,
                                              bool dry_run = false);

}  // namespace tmk::io::kicad
