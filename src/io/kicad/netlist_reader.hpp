// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>

#include "model/board.hpp"
#include "model/netlist.hpp"

namespace tmk::io {

// Parses a KiCad s-expression netlist (format "E", from kicad-cli sch export netlist --format kicadsexpr).
model::Netlist read_netlist_file(const std::string& path);

// Runs `kicad-cli sch export netlist` on a schematic and parses the result. Throws if kicad-cli fails.
model::Netlist netlist_from_schematic(const std::string& sch_path, const std::string& tmp_dir);

// Copies the netlist's pin types onto the board's pads that have none (matched by reference and pad number), so a board
// saved without them (pintype is optional in the file) can be read with the schematic's pin types. Returns the pads filled.
int apply_pin_types(model::Board& b, const model::Netlist& nl);

}  // namespace tmk::io
