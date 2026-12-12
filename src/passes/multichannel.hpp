// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Repeated-channel / multi-channel sub-circuit detection and copper replication (doc 18 C4):
// Detects geometrically and topologically isomorphic sub-circuits (e.g. audio channels, motor
// phases, BMS cell monitors, LED arrays), maps their exact rigid 2D transform (translation +
// 0/90/180/270-degree rotation) and local-net bijection, and replicates DRC-checked copper from
// the template channel onto each replica channel transactionally.
#include <map>
#include <string>
#include <vector>

#include "model/board.hpp"
#include "model/rules.hpp"

namespace tmk::passes {

struct MultiChannelOptions {
  int min_footprints = 2;       // minimum footprints per channel sub-circuit
  int max_footprints = 64;      // maximum footprints per channel sub-circuit
  int max_local_net_pads = 8;   // nets with more pads than this are treated as global (e.g. GND/VCC)
  Coord pos_tol = 100'000;      // position match tolerance for rigid transform verification (0.1 mm)
  bool soft_zones = false;      // as RouterOptions::soft_zones
};

struct ChannelReplica {
  int anchor_template_fp = -1;
  int anchor_replica_fp = -1;
  model::Point origin_template{};
  model::Point origin_replica{};
  int rot_deg = 0;  // 0, 90, 180, or 270 (CCW in Y-up / KiCad footprint angle convention)
  std::vector<int> footprints;                  // replica footprint indices in template order
  std::map<model::NetId, model::NetId> net_map; // template local net -> replica local net
};

struct ChannelGroup {
  std::vector<int> template_footprints;
  std::vector<model::NetId> template_local_nets;
  std::vector<ChannelReplica> replicas;
};

struct ReplicateResult {
  int groups_found = 0;
  int replicas_found = 0;
  int nets_replicated = 0;
  int nets_skipped_drc = 0;
  int tracks_added = 0;
  int vias_added = 0;
};

// Detects all repeated isomorphic sub-circuit groups on `board`. Deterministic.
std::vector<ChannelGroup> detect_repeated_channels(const model::Board& board, const MultiChannelOptions& opt = {});

// Transforms a point `p` from a template channel into a replica's coordinate frame.
model::Point transform_channel_point(const ChannelReplica& rep, model::Point p);

// Replicates copper of template local nets (from `template_tracks`/`template_vias` plus any pre-routed
// tracks/vias on `board`) onto every replica channel, checking every segment and via against exact DRC.
// Commits each replica net atomically into `out_tracks` and `out_vias` only if 100% DRC-clean.
ReplicateResult replicate_channel_copper(const model::Board& board, const model::DesignRules& rules,
                                         const std::vector<ChannelGroup>& groups,
                                         const std::vector<model::Track>& template_tracks,
                                         const std::vector<model::Via>& template_vias,
                                         std::vector<model::Track>& out_tracks, std::vector<model::Via>& out_vias,
                                         bool soft_zones = false);

}  // namespace tmk::passes
