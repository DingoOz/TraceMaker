// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Corridor Route Guides (user-drawn routing corridors):
// Lets designers sketch rough routing corridors on KiCad user layers (User.Drawings, User.Eco1, User.Eco2,
// User.Comments, User.1..User.9) annotated with a `guide:<PATTERN>[:hard][:width=MM][:layer=L1,L2][:pen=F]`
// text label, or specify corridors via `--route-guide`. Matched nets/buses/classes are steered inside their
// corridor (soft penalty by default, or hard confinement with `:hard`).
#include <array>
#include <string>
#include <vector>

#include "geom/point.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "route/bus.hpp"

namespace tmk::route {

struct RouteGuide {
  std::string name;                                  // human-readable label (e.g. "SPI*")
  std::string pattern;                               // net/bus/@class/@bus selector
  std::string source;                                // "board:User.Drawings" or "option"
  std::vector<model::NetId> nets;                    // resolved nets on the board
  std::vector<std::array<geom::Point, 2>> segments;  // centerline segments
  std::vector<std::vector<geom::Point>> polygons;    // filled corridor polygons (from gr_rect / gr_poly)
  Coord radius = 2'000'000;                          // corridor half-width around `segments`, nm (default 2 mm)
  model::LayerMask layers = 0;                       // 0 = all copper layers; non-zero = restricted layers
  bool hard = false;                                 // true: confine search strictly inside corridor (+ pad halos)
  double penalty = 1.5;                              // pitches per lattice step outside corridor when soft
};

// Scans board-level graphics and `guide:...` text annotations on KiCad user layers and resolves each guide
// against `board` nets, `rules` net classes, and `buses`. Warnings (e.g. unmatched pattern or orphan label)
// are appended to `notes` if non-null.
std::vector<RouteGuide> parse_board_route_guides(const model::Board& board, const model::DesignRules& rules,
                                                 const std::vector<BusGroup>& buses = {},
                                                 std::vector<std::string>* notes = nullptr);

// Parses a CLI `--route-guide` spec:
//   PATTERN:x1,y1;x2,y2[;x3,y3...][:width=MM][:hard][:pen=F][:layer=L1,L2][:poly]
// Coordinates and width are in millimetres. Throws std::runtime_error on malformed spec.
RouteGuide parse_route_guide_spec(const model::Board& board, const model::DesignRules& rules,
                                  const std::vector<BusGroup>& buses, const std::string& spec);

}  // namespace tmk::route
