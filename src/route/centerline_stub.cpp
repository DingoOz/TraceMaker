// SPDX-License-Identifier: GPL-3.0-or-later
#include "route/centerline_stub.hpp"

#include <cmath>
#include <map>
#include <set>
#include <utility>

#include "route/obstacles.hpp"

namespace tmk::route {
namespace {

constexpr double kPi = 3.14159265358979323846;

// Unit outward centerline vector (ux, uy) and half-length along that axis for an SMD pad.
bool pad_outward_axis(const model::Board& board, const model::Pad& pad, double& ux, double& uy, Coord& half_long) {
  if (pad.footprint < 0 || static_cast<std::size_t>(pad.footprint) >= board.footprints.size()) return false;
  const auto& fp = board.footprints[static_cast<std::size_t>(pad.footprint)];
  const double dx_fp = static_cast<double>(pad.pos.x - fp.pos.x);
  const double dy_fp = static_cast<double>(pad.pos.y - fp.pos.y);
  if (std::hypot(dx_fp, dy_fp) < 1e4) return false;  // center thermal pad, not a perimeter pin

  // Pad local X axis rotated by pad.angle (KiCad board coords: angle CCW in Y-up => cos, -sin in Y-down).
  const double rad = pad.angle * kPi / 180.0;
  const double ax_x = std::cos(rad), ax_y = -std::sin(rad);
  const double ay_x = std::sin(rad), ay_y = std::cos(rad);

  if (pad.size_x > pad.size_y) {
    ux = ax_x;
    uy = ax_y;
    half_long = pad.size_x / 2;
  } else if (pad.size_y > pad.size_x) {
    ux = ay_x;
    uy = ay_y;
    half_long = pad.size_y / 2;
  } else {
    // Square pad: pick whichever local axis aligns more closely with outward direction from footprint center.
    const double dot_x = std::fabs(dx_fp * ax_x + dy_fp * ax_y);
    const double dot_y = std::fabs(dx_fp * ay_x + dy_fp * ay_y);
    if (dot_x >= dot_y) {
      ux = ax_x;
      uy = ax_y;
      half_long = pad.size_x / 2;
    } else {
      ux = ay_x;
      uy = ay_y;
      half_long = pad.size_y / 2;
    }
  }
  // Flip sign so (ux, uy) points away from the footprint centroid.
  if (dx_fp * ux + dy_fp * uy < 0) {
    ux = -ux;
    uy = -uy;
  }
  return true;
}

int single_copper_layer(const model::Board& board, model::LayerMask mask) {
  int found = -1;
  for (int l = 0; l < board.copper_count(); ++l) {
    if (mask & model::layer_bit(l)) {
      if (found >= 0) return -1;  // spans multiple copper layers (THT)
      found = l;
    }
  }
  return found;
}

}  // namespace

CenterlineStubResult plan_centerline_stubs(const model::Board& board, const model::DesignRules& rules,
                                           const CenterlineStubOptions& opt) {
  CenterlineStubResult res;
  // Count pads per net so we skip single-pad / unconnected nets.
  std::map<model::NetId, int> net_pads;
  for (const auto& p : board.pads)
    if (p.net > 0) ++net_pads[p.net];

  // Skip pads that already have a track touching their center.
  std::set<std::tuple<model::NetId, int, Coord, Coord>> touched;
  for (const auto& t : board.tracks) {
    if (t.net <= 0) continue;
    touched.insert({t.net, t.layer, t.a.x, t.a.y});
    touched.insert({t.net, t.layer, t.b.x, t.b.y});
  }

  model::Board w = board;
  Obstacles obs(w, rules);
  obs.set_soft_zones(opt.soft_zones);

  const Coord off = std::max<Coord>(10'000, opt.pitch / 2);

  for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
    const auto& pad = board.pads[pi];
    if (pad.net <= 0 || net_pads[pad.net] < 2) continue;
    const int layer = single_copper_layer(board, pad.copper);
    if (layer < 0) continue;  // SMD single-layer pads only
    if (touched.count({pad.net, layer, pad.pos.x, pad.pos.y})) continue;

    double ux = 0, uy = 0;
    Coord half_long = 0;
    if (!pad_outward_axis(board, pad, ux, uy, half_long)) continue;
    ++res.pads_checked;

    const auto& nc = rules.class_for(board.nets[static_cast<std::size_t>(pad.net)].name);
    const Coord class_w = nc.track_width > 0 ? nc.track_width : 200'000;
    const Coord min_w = rules.minimums.track_width > 0 ? std::min(class_w, rules.minimums.track_width) : class_w;
    const Coord clear = std::max<Coord>(nc.clearance, rules.minimums.clearance);

    // Choose the widest width in {class_w, min_w} that can leave on the exact centerline.
    const Coord base_reach = std::max(opt.min_stub_len, half_long + clear + min_w);
    auto make_pt = [&](Coord along, Coord lateral) -> model::Point {
      const double px = -uy, py = ux;  // perpendicular unit vector
      return {pad.pos.x + static_cast<Coord>(std::llround(ux * static_cast<double>(along) + px * static_cast<double>(lateral))),
              pad.pos.y + static_cast<Coord>(std::llround(uy * static_cast<double>(along) + py * static_cast<double>(lateral)))};
    };

    Coord chosen_w = 0;
    for (const Coord cand_w : {class_w, min_w}) {
      if (cand_w <= 0 || cand_w == chosen_w) continue;
      const model::Point tip0 = make_pt(base_reach, 0);
      if (obs.segment_ok(pad.pos, tip0, layer, cand_w, pad.net)) {
        chosen_w = cand_w;
        break;
      }
    }
    if (chosen_w <= 0) continue;

    // Detect whether this pad actually has zero/tight lateral slack: shifting the exit point by +/- pitch/2
    // laterally at the pad's outer edge collides with neighboring pads.
    const Coord edge_reach = half_long + clear;
    const model::Point tip_pos = make_pt(edge_reach, off);
    const model::Point tip_neg = make_pt(edge_reach, -off);
    const bool tight = !obs.segment_ok(pad.pos, tip_pos, layer, chosen_w, pad.net) ||
                       !obs.segment_ok(pad.pos, tip_neg, layer, chosen_w, pad.net);
    if (tight) ++res.tight_pads;
    if (opt.only_tight_pads && !tight) continue;

    // Extend along the exact centerline until the tip has lateral room on both sides (or hits max_stub_len).
    Coord best_reach = base_reach;
    for (Coord r = base_reach; r <= opt.max_stub_len; r += std::max<Coord>(20'000, opt.step_len)) {
      const model::Point tip = make_pt(r, 0);
      if (!obs.segment_ok(pad.pos, tip, layer, chosen_w, pad.net)) break;
      best_reach = r;
      // Stop once the tip itself can step laterally by +/- off (i.e., it has escaped the fine-pitch pad row!).
      const model::Point lat_a = make_pt(r, off);
      const model::Point lat_b = make_pt(r, -off);
      if (obs.segment_ok(tip, lat_a, layer, chosen_w, pad.net) && obs.segment_ok(tip, lat_b, layer, chosen_w, pad.net)) break;
    }

    model::Track stub;
    stub.a = pad.pos;
    stub.b = make_pt(best_reach, 0);
    stub.width = chosen_w;
    stub.layer = layer;
    stub.net = pad.net;
    w.tracks.push_back(stub);
    obs.add_track(static_cast<int>(w.tracks.size()) - 1, static_cast<int>(pi));
    res.stubs.push_back(stub);
    ++res.stubs_placed;
  }
  return res;
}

}  // namespace tmk::route
