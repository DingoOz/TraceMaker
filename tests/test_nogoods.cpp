// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for the router's nogood cache (Fix #2):
// 1. via_retry_on on connection 2k must not collide with normal search on connection 2k + 1.
// 2. via_override (neck-down via) must not collide with force_escapes when neck_width() == 0.
// 3. When rip_up is disabled, pass 0 must not restrict strict search to 2 windows ("left to negotiation")
//    and cache a nogood that blocks the 20 mm / whole-board strict windows.
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "route/router.hpp"

using namespace tmk;

namespace {

model::Board make_two_layer_board(Coord x0, Coord y0, Coord x1, Coord y1) {
  model::Board b;
  b.layers.push_back({0, "F.Cu", "F.Cu", "signal", "", 0});
  b.layers.push_back({31, "B.Cu", "B.Cu", "signal", "", 1});
  b.copper = {0, 1};
  b.nets.push_back({0, "", -1});
  b.vias_tented = true;
  auto edge = [&](geom::Point a, geom::Point c) {
    model::Graphic g;
    g.kind = model::Graphic::Kind::Line;
    g.layer = "Edge.Cuts";
    g.a = a;
    g.b = c;
    g.width = 50'000;
    b.graphics.push_back(g);
  };
  edge({x0, y0}, {x1, y0});
  edge({x1, y0}, {x1, y1});
  edge({x1, y1}, {x0, y1});
  edge({x0, y1}, {x0, y0});
  return b;
}

model::NetId add_net(model::Board& b, const std::string& name) {
  const auto id = static_cast<model::NetId>(b.nets.size());
  b.nets.push_back({id, name, -1});
  b.net_index[name] = id;
  return id;
}

void add_smd_pad(model::Board& b, const std::string& ref, const std::string& num, geom::Point pos, int layer, model::NetId net,
                 Coord sx = 500'000, Coord sy = 500'000) {
  model::Footprint fp;
  fp.reference = ref;
  fp.pos = pos;
  fp.back = layer != 0;
  const int fpi = static_cast<int>(b.footprints.size());
  model::Pad p;
  p.number = num;
  p.type = model::PadType::Smd;
  p.shape = model::PadShape::Rect;
  p.pos = pos;
  p.size_x = sx;
  p.size_y = sy;
  p.net = net;
  p.copper = model::layer_bit(layer);
  p.layers = {layer == 0 ? "F.Cu" : "B.Cu"};
  p.footprint = fpi;
  const int pi = static_cast<int>(b.pads.size());
  b.pads.push_back(p);
  fp.pads.push_back(pi);
  b.footprints.push_back(fp);
}

void add_keepout(model::Board& b, Coord x0, Coord y0, Coord x1, Coord y1, model::LayerMask layers, bool tracks = true, bool vias = true) {
  model::Zone z;
  z.rule_area = true;
  z.keepout_tracks = tracks;
  z.keepout_vias = vias;
  z.copper = layers;
  z.outline = {{{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}}};
  b.zones.push_back(z);
}

int drc_errors(model::Board b, const model::DesignRules& r, const route::RouteResult& res) {
  for (const auto& t : res.tracks) b.tracks.push_back(t);
  for (const auto& v : res.vias) b.vias.push_back(v);
  int n = 0;
  for (const auto& v : drc::run_drc(b, r).violations)
    if (v.severity == "error" && v.type != "unconnected_items") ++n;
  return n;
}

}  // namespace

TEST_CASE("nogoods: failed via_retry on connection 0 does not skip connection 1", "[route][nogoods]") {
  model::DesignRules r;
  r.minimums.track_width = 200'000;
  r.minimums.clearance = 200'000;
  r.minimums.via_diameter = 600'000;
  r.minimums.through_hole_diameter = 300'000;
  r.minimums.via_annular_width = 100'000;
  r.minimums.copper_edge_clearance = 200'000;
  model::NetClass nc;
  nc.name = "Default";
  nc.track_width = 200'000;
  nc.clearance = 200'000;
  nc.via_diameter = 600'000;
  nc.via_drill = 300'000;
  r.classes.push_back(nc);

  auto b = make_two_layer_board(0, 0, 20'000'000, 20'000'000);
  const auto n0 = add_net(b, "STUCK");
  const auto n1 = add_net(b, "FREE");

  // Connection 0 (shorter, 2 mm): source pad sealed inside a keepout ring on both layers so both its normal search
  // and its via_retry fail with empty routed_items_in(wb).
  add_smd_pad(b, "U0", "1", {5'000'000, 5'000'000}, 0, n0);
  add_smd_pad(b, "U0", "2", {7'000'000, 5'000'000}, 0, n0);
  add_keepout(b, 4'000'000, 4'000'000, 4'300'000, 6'000'000, model::layer_bit(0) | model::layer_bit(1));
  add_keepout(b, 5'700'000, 4'000'000, 6'000'000, 6'000'000, model::layer_bit(0) | model::layer_bit(1));
  add_keepout(b, 4'000'000, 4'000'000, 6'000'000, 4'300'000, model::layer_bit(0) | model::layer_bit(1));
  add_keepout(b, 4'000'000, 5'700'000, 6'000'000, 6'000'000, model::layer_bit(0) | model::layer_bit(1));

  // Connection 1 (longer, 4 mm): completely unobstructed, also with empty routed_items_in(wb) when first tried.
  add_smd_pad(b, "U1", "1", {5'000'000, 12'000'000}, 0, n1);
  add_smd_pad(b, "U1", "2", {9'000'000, 12'000'000}, 0, n1);

  route::RouterOptions opt;
  opt.work_budget = 1'000'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;
  opt.via_retry = true;
  opt.rip_up = false;
  opt.max_passes = 1;
  opt.max_restarts = 0;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 2);
  CHECK(res.routed == 1);
  CHECK(drc_errors(b, r, res) == 0);
}

TEST_CASE("nogoods: neck-down via_override runs even when neck_width is 0", "[route][nogoods]") {
  model::DesignRules r;
  r.minimums.track_width = 150'000;       // matches class track_width -> neck_width() == 0
  r.minimums.clearance = 150'000;
  r.minimums.via_diameter = 400'000;      // neck-down via is 0.4/0.2 mm
  r.minimums.through_hole_diameter = 200'000;
  r.minimums.via_annular_width = 100'000;
  r.minimums.copper_edge_clearance = 150'000;
  model::NetClass nc;
  nc.name = "Default";
  nc.track_width = 150'000;
  nc.clearance = 150'000;
  nc.via_diameter = 1'000'000;            // class via (1.0 mm) is too wide for the 0.85 mm pocket
  nc.via_drill = 500'000;
  r.classes.push_back(nc);

  auto b = make_two_layer_board(0, 0, 16'000'000, 16'000'000);
  const auto n0 = add_net(b, "NECKVIA");
  // Source on F.Cu at (5, 5), target on B.Cu at (10, 5).
  add_smd_pad(b, "U0", "1", {5'000'000, 5'000'000}, 0, n0, 300'000, 300'000);
  add_smd_pad(b, "U0", "2", {10'000'000, 5'000'000}, 1, n0, 500'000, 500'000);

  // Seal F.Cu around (5, 5) leaving an interior pocket x in [4.5, 6.2], y in [4.55, 5.45] (0.90 mm tall):
  // - Track keepout on F.Cu only, via keepout off -> a via at (5.8, 5.0) must clear the F.Cu keepout walls?
  //   Keepouts check `closer_than(s, area, 1)` where s has radius d/2 + margin:
  //   class via radius 0.5 mm > 0.45 mm half-height (blocked!), neck-down via radius 0.2 mm + margin < 0.45 mm (fits!).
  add_keepout(b, 4'200'000, 4'200'000, 4'500'000, 5'800'000, model::layer_bit(0), true, true);
  add_keepout(b, 6'200'000, 4'200'000, 6'500'000, 5'800'000, model::layer_bit(0), true, true);
  add_keepout(b, 4'200'000, 4'200'000, 6'500'000, 4'550'000, model::layer_bit(0), true, true);
  add_keepout(b, 4'200'000, 5'450'000, 6'500'000, 5'800'000, model::layer_bit(0), true, true);

  route::RouterOptions opt;
  opt.work_budget = 1'000'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;
  opt.via_retry = false;
  opt.rip_up = false;
  opt.max_passes = 1;
  opt.max_restarts = 0;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 1);
  CHECK(res.routed == 1);
  CHECK(res.necked == 1);
  CHECK(drc_errors(b, r, res) == 0);
}

TEST_CASE("nogoods: strict-only mode (rip_up = false) tries 20 mm window instead of stopping at pass-0 2-window cap", "[route][nogoods]") {
  model::DesignRules r;
  r.minimums.track_width = 200'000;
  r.minimums.clearance = 200'000;
  r.minimums.via_diameter = 600'000;
  r.minimums.through_hole_diameter = 300'000;
  r.minimums.via_annular_width = 100'000;
  r.minimums.copper_edge_clearance = 200'000;
  model::NetClass nc;
  nc.name = "Default";
  nc.track_width = 200'000;
  nc.clearance = 200'000;
  nc.via_diameter = 600'000;
  nc.via_drill = 300'000;
  r.classes.push_back(nc);

  auto b = make_two_layer_board(0, 0, 30'000'000, 30'000'000);
  const auto n0 = add_net(b, "DETOUR");
  // Pads 2 mm apart at x = 10 mm, y = 14..16 mm. Pass 0 windows extend 2.5 mm and 6.5 mm (up to x = 16.5 mm).
  // A wall from x = 0 to x = 22 mm at y = 15 mm forces a detour past x = 22 mm (needs pass 1's 20.5 mm window).
  add_smd_pad(b, "U0", "1", {10'000'000, 14'000'000}, 0, n0);
  add_smd_pad(b, "U0", "2", {10'000'000, 16'000'000}, 0, n0);
  add_keepout(b, 0, 14'800'000, 22'000'000, 15'200'000, model::layer_bit(0) | model::layer_bit(1));

  route::RouterOptions opt;
  opt.work_budget = 2'000'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;
  opt.allow_vias = false;
  opt.via_retry = false;
  opt.rip_up = false;
  opt.max_passes = 2;
  opt.max_restarts = 0;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 1);
  CHECK(res.routed == 1);
  CHECK(drc_errors(b, r, res) == 0);
}
