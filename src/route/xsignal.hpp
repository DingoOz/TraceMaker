// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// xSignals (cross-passive pin-to-pin signal paths): stitches signal nets across two-pin series
// passive components (termination resistors, AC-coupling capacitors, ferrite beads, series inductors) so skew/length
// matching and reference-return audits operate on full driver-to-receiver electrical paths instead of stopping at
// each series passive.
#include <cstdint>
#include <string>
#include <vector>

#include "drc/length.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::route {

struct XSignalOptions {
  // Extra footprint reference patterns (KiCad wildcards, e.g. "FL*", "U_ESD*") treated as 2-pin series passives
  // in addition to the default R*, C*, L*, FB* two-pin components between two non-supply signal nets.
  std::vector<std::string> extra_passives;
  // Maximum number of series passives traversed in a single xSignal chain (guards against pathological chains).
  int max_hops = 4;
  // Include pad-to-pad distance across each traversed series passive in length totals.
  bool include_passive_body = true;
};

struct XSignal {
  std::string name;                  // e.g. "U1.3->U2.7" or net-derived name
  int start_pad = -1;                // board pad index of first endpoint (non-series footprint)
  int end_pad = -1;                  // board pad index of second endpoint (non-series footprint)
  std::vector<model::NetId> nets;    // ordered chain of distinct nets along the path
  std::vector<int> passives;         // footprint indices of series passives traversed (size == nets.size() - 1)
  Coord passive_body_length = 0;     // sum of pad-to-pad distances across `passives`, nm
};

struct XSignalGroup {
  std::string name;
  std::vector<XSignal> members;
  Coord skew_limit = 0;              // nm; 0 = measure/report only
  std::string source;                // "auto", "option", or "bus"
};

struct XSignalMemberStats {
  std::string name;
  std::vector<model::NetId> nets;
  std::vector<int> passives;
  bool routed = false;               // every constituent net is joined
  double track_length = 0;           // nm
  double via_length = 0;             // nm
  double passive_length = 0;         // nm
  double total_length = 0;           // nm (track + via + passive)
  int vias = 0;
};

struct XSignalGroupStats {
  std::string name;
  Coord skew_limit = 0;
  std::vector<XSignalMemberStats> members;
  int routed = 0;
  double length_min = 0, length_max = 0;
  double skew() const { return length_max - length_min; }
  bool within_limit() const { return skew_limit <= 0 || routed < 2 || skew() <= static_cast<double>(skew_limit); }
};

// True when footprint `fp_idx` is a two-pad series passive (R*, C*, L*, FB*, or matching `extra_passives`)
// whose two electrical pads sit on two distinct non-supply, non-ground signal nets. Decoupling capacitors
// (one pad on supply/GND) return false.
bool is_series_passive(const model::Board& b, int fp_idx, const std::vector<std::string>& extra_passives = {});

// Detects all end-to-end xSignals on `b` that traverse at least one series passive. Deterministic ascending order.
std::vector<XSignal> detect_xsignals(const model::Board& b, const XSignalOptions& opt = {});

// Builds an xSignal group from a CLI spec "NAME=PATTERN" (using bus_pattern_match on net names). Every matched
// net is stitched across any connected series passives into an xSignal. Throws std::runtime_error on invalid spec.
XSignalGroup xsignal_group_from_option(const model::Board& b, const std::string& spec, Coord skew_limit = 0,
                                       const XSignalOptions& opt = {});

// Expands a bus group (e.g. from --bus / --buses) into an XSignalGroup when at least one member net traverses
// a series passive. Returns an empty group if no member crosses a series passive.
XSignalGroup xsignal_group_from_nets(const model::Board& b, const std::string& name,
                                     const std::vector<model::NetId>& seed_nets, Coord skew_limit = 0,
                                     const XSignalOptions& opt = {});

// Given seed nets (e.g. for return-path audit or critical nets), returns all additional continuation nets
// reachable from `seed_nets` across series passives (sorted, deduplicated, excluding `seed_nets` themselves).
std::vector<model::NetId> expand_nets_across_passives(const model::Board& b,
                                                      const std::vector<model::NetId>& seed_nets,
                                                      const XSignalOptions& opt = {});

// Measures an XSignalGroup on the given copper (same length model as BusStats: tracks + via heights + passive body).
XSignalGroupStats measure_xsignal_group(const model::Board& b, const drc::ViaHeights& vh,
                                        const std::vector<model::Track>& tracks,
                                        const std::vector<model::ArcTrack>& arcs,
                                        const std::vector<model::Via>& vias,
                                        const std::vector<std::uint8_t>& net_routed,
                                        const XSignalGroup& g, bool include_passive_body = true);

}  // namespace tmk::route
