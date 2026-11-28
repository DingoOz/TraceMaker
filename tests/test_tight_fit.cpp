// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for Fix #3:
// 1. Routed copper uses the same tight (margin = 0) fallback as fixed copper in point_state(), allowing
//    parallel tracks to pack at legal minimum spacing instead of being bloated by +0.71 * pitch.
// 2. Vias sit at exact lattice points and are checked with margin = 0 in via_cost_at(), allowing tight
//    via sites that were previously rejected by the +0.71 * pitch track sweep margin.
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>
#include <vector>

#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "route/obstacles.hpp"
#include "route/router.hpp"

using namespace tmk;

namespace {

model::DesignRules make_rules() {
  model::DesignRules r;
  r.minimums.track_width = 200'000;
  r.minimums.clearance = 200'000;
  r.minimums.via_diameter = 600'000;
  r.minimums.through_hole_diameter = 300'000;
  r.minimums.via_annular_width = 100'000;
  r.minimums.copper_edge_clearance = 200'000;
  r.minimums.hole_clearance = 200'000;
  r.minimums.hole_to_hole = 200'000;
  model::NetClass nc;
  nc.name = "Default";
  nc.track_width = 200'000;
  nc.clearance = 200'000;
  nc.via_diameter = 600'000;
  nc.via_drill = 300'000;
  r.classes.push_back(nc);
  return r;
}

model::DesignRules make_uncached_rules() {
  auto r = make_rules();
  model::CustomRule cr;
  cr.name = "force_exact";
  cr.condition = "A.NetName == '__unused__'";
  model::Constraint c;
  c.type = "clearance";
  c.min = 200'000;
  cr.constraints.push_back(c);
  r.custom.push_back(std::move(cr));
  return r;
}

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
                 Coord sx = 400'000, Coord sy = 400'000) {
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

void add_keepout(model::Board& b, Coord x0, Coord y0, Coord x1, Coord y1, model::LayerMask layers) {
  model::Zone z;
  z.rule_area = true;
  z.keepout_tracks = true;
  z.keepout_vias = true;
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

TEST_CASE("tight routed-copper fallback packs two parallel tracks at legal minimum spacing", "[route][tight]") {
  // Corridor x in [5, 9] mm between keepouts at y <= 4.70 mm and y >= 5.50 mm (0.80 mm free).
  // Both y = 4.90 and y = 5.30 clear the fixed walls with the +0.071 mm lattice margin; T1 routes
  // first along y = 5.30, leaving y = 4.90 legal only at margin = 0 for T0.
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 14'000'000, 10'000'000);
  const auto n0 = add_net(b, "T0");
  const auto n1 = add_net(b, "T1");

  add_smd_pad(b, "A1", "1", {2'000'000, 4'900'000}, 0, n0, 200'000, 200'000);
  add_smd_pad(b, "A2", "1", {12'000'000, 4'900'000}, 0, n0, 200'000, 200'000);
  add_smd_pad(b, "B1", "1", {3'000'000, 5'300'000}, 0, n1, 200'000, 200'000);
  add_smd_pad(b, "B2", "1", {11'000'000, 5'300'000}, 0, n1, 200'000, 200'000);

  add_keepout(b, 5'000'000, 0, 9'000'000, 4'700'000, model::layer_bit(0) | model::layer_bit(1));
  add_keepout(b, 5'000'000, 5'500'000, 9'000'000, 10'000'000, model::layer_bit(0) | model::layer_bit(1));

  route::RouterOptions opt;
  opt.pitch = 100'000;
  opt.work_budget = 1'000'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;
  opt.allow_vias = false;
  opt.rip_up = false;
  opt.via_retry = false;
  opt.max_restarts = 0;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 2);
  CHECK(res.routed == 2);
  CHECK(res.failures.empty());
  CHECK(drc_errors(b, r, res) == 0);

  const auto r_exact = make_uncached_rules();
  model::Board b_check = b;
  REQUIRE(route::Obstacles(b_check, r_exact).needs_exact_routing());
  const auto res_exact = route::Router(b, r_exact, opt).run();
  CHECK(res_exact.routed == 2);
  REQUIRE(res_exact.tracks.size() == res.tracks.size());
  for (std::size_t i = 0; i < res.tracks.size(); ++i) {
    CHECK(res_exact.tracks[i].a == res.tracks[i].a);
    CHECK(res_exact.tracks[i].b == res.tracks[i].b);
    CHECK(res_exact.tracks[i].layer == res.tracks[i].layer);
    CHECK(res_exact.tracks[i].width == res.tracks[i].width);
  }
  CHECK(drc_errors(b, r_exact, res_exact) == 0);

  // Also verify negotiated mode (opt.rip_up = true): T1 is pinned with first_nets, so T0 packs
  // beside it at margin = 0 via tight_ok() with 0 rips instead of getting stuck.
  opt.rip_up = true;
  opt.first_nets = {"T1"};
  const auto res_neg = route::Router(b, r, opt).run();
  CHECK(res_neg.routed == 2);
  CHECK(res_neg.rips == 0);
  CHECK(drc_errors(b, r, res_neg) == 0);
  const auto res_neg_exact = route::Router(b, r_exact, opt).run();
  CHECK(res_neg_exact.routed == 2);
  CHECK(res_neg_exact.rips == 0);
  REQUIRE(res_neg_exact.tracks.size() == res_neg.tracks.size());
  for (std::size_t i = 0; i < res_neg.tracks.size(); ++i) {
    CHECK(res_neg_exact.tracks[i].a == res_neg.tracks[i].a);
    CHECK(res_neg_exact.tracks[i].b == res_neg.tracks[i].b);
    CHECK(res_neg_exact.tracks[i].layer == res_neg.tracks[i].layer);
    CHECK(res_neg_exact.tracks[i].width == res_neg.tracks[i].width);
  }
  CHECK(drc_errors(b, r_exact, res_neg_exact) == 0);
}

TEST_CASE("exact via check (margin = 0) allows vias in tight sites without false enclosure", "[route][tight]") {
  // Source on F.Cu at (5.0, 5.0) inside a pocket whose interior y spans [4.68, 5.32] (0.64 mm tall): a 0.60 mm
  // via at y = 5.00 fits; the old +0.071 mm margin inflated it to 0.742 mm and falsely blocked every site.
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 14'000'000, 10'000'000);
  const auto n0 = add_net(b, "TVIA");

  add_smd_pad(b, "U0", "1", {5'000'000, 5'000'000}, 0, n0, 300'000, 300'000);
  add_smd_pad(b, "U0", "2", {10'000'000, 5'000'000}, 1, n0, 400'000, 400'000);

  add_keepout(b, 4'200'000, 4'200'000, 4'500'000, 5'800'000, model::layer_bit(0));
  add_keepout(b, 6'200'000, 4'200'000, 6'500'000, 5'800'000, model::layer_bit(0));
  add_keepout(b, 4'200'000, 4'200'000, 6'500'000, 4'680'000, model::layer_bit(0));
  add_keepout(b, 4'200'000, 5'320'000, 6'500'000, 5'800'000, model::layer_bit(0));

  route::RouterOptions opt;
  opt.pitch = 100'000;
  opt.work_budget = 1'000'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;
  opt.via_retry = false;
  opt.max_restarts = 0;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 1);
  CHECK(res.routed == 1);
  CHECK(res.vias.size() == 1);
  CHECK(res.failures.empty());
  CHECK(drc_errors(b, r, res) == 0);

  const auto r_exact = make_uncached_rules();
  model::Board b_check = b;
  REQUIRE(route::Obstacles(b_check, r_exact).needs_exact_routing());
  const auto res_exact = route::Router(b, r_exact, opt).run();
  CHECK(res_exact.routed == 1);
  REQUIRE(res_exact.vias.size() == 1);
  REQUIRE(res.vias.size() == 1);
  CHECK(res_exact.vias[0].pos == res.vias[0].pos);
  CHECK(drc_errors(b, r_exact, res_exact) == 0);

  // Also verify strict-only mode (opt.rip_up = false => strict_pass = false): places the tight via immediately.
  opt.rip_up = false;
  const auto res_strict = route::Router(b, r, opt).run();
  CHECK(res_strict.routed == 1);
  CHECK(res_strict.vias.size() == 1);
  CHECK(drc_errors(b, r, res_strict) == 0);
  const auto res_strict_exact = route::Router(b, r_exact, opt).run();
  CHECK(res_strict_exact.routed == 1);
  REQUIRE(res_strict_exact.vias.size() == 1);
  REQUIRE(res_strict.vias.size() == 1);
  CHECK(res_strict_exact.vias[0].pos == res_strict.vias[0].pos);
  CHECK(drc_errors(b, r_exact, res_strict_exact) == 0);
}
