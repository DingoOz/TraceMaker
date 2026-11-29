// SPDX-License-Identifier: GPL-3.0-or-later
// Regression tests for Fix #4 (D153 via_retry gating):
// 1. Enclosed (source or target) and window-exhausted strict searches are never retried by via_retry,
//    saving zero-value search expansions and search starts.
// 2. When a strict search hits its expansion cap (Miss::Budget) crowding one layer, via_retry switches
//    layers with cheaper vias and routes the connection (with cached vs uncached exact parity).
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

void check_no_wasted_via_retry(const model::Board& b, const model::DesignRules& r, route::RouterOptions opt) {
  opt.via_retry = false;
  const auto res_off = route::Router(b, r, opt).run();
  opt.via_retry = true;
  const auto res_on = route::Router(b, r, opt).run();

  CHECK(res_on.routed == 0);
  CHECK(res_on.via_retried == 0);
  CHECK(res_on.expansions == res_off.expansions);
  CHECK(res_on.work.total().searches == res_off.work.total().searches);
}

}  // namespace

TEST_CASE("via_retry skips enclosed and window-exhausted misses without wasting expansions", "[route][via_retry]") {
  const auto r = make_rules();
  const model::LayerMask both = model::layer_bit(0) | model::layer_bit(1);

  route::RouterOptions opt;
  opt.pitch = 100'000;
  opt.gpu_device = -1;
  opt.rip_up = false;
  opt.max_restarts = 0;
  opt.max_passes = 1;
  opt.work_budget = 1'000'000;
  opt.time_limit_s = 60;

  SECTION("source enclosed") {
    auto b = make_two_layer_board(0, 0, 20'000'000, 12'000'000);
    const auto n = add_net(b, "SRC_ENC");
    add_smd_pad(b, "U1", "1", {4'000'000, 6'000'000}, 0, n);
    add_smd_pad(b, "U2", "1", {16'000'000, 6'000'000}, 0, n);
    add_keepout(b, 2'500'000, 4'500'000, 3'000'000, 7'500'000, both);
    add_keepout(b, 5'000'000, 4'500'000, 5'500'000, 7'500'000, both);
    add_keepout(b, 2'500'000, 4'500'000, 5'500'000, 5'000'000, both);
    add_keepout(b, 2'500'000, 7'000'000, 5'500'000, 7'500'000, both);
    check_no_wasted_via_retry(b, r, opt);
  }

  SECTION("target enclosed") {
    auto b = make_two_layer_board(0, 0, 20'000'000, 12'000'000);
    const auto n = add_net(b, "DST_ENC");
    add_smd_pad(b, "U1", "1", {4'000'000, 6'000'000}, 0, n);
    add_smd_pad(b, "U2", "1", {16'000'000, 6'000'000}, 0, n);
    add_keepout(b, 14'500'000, 4'500'000, 15'000'000, 7'500'000, both);
    add_keepout(b, 17'000'000, 4'500'000, 17'500'000, 7'500'000, both);
    add_keepout(b, 14'500'000, 4'500'000, 17'500'000, 5'000'000, both);
    add_keepout(b, 14'500'000, 7'000'000, 17'500'000, 7'500'000, both);
    check_no_wasted_via_retry(b, r, opt);
  }

  SECTION("window exhausted") {
    auto b = make_two_layer_board(0, 0, 30'000'000, 30'000'000);
    const auto n = add_net(b, "WIN_EXH");
    add_smd_pad(b, "U1", "1", {10'000'000, 15'000'000}, 0, n);
    add_smd_pad(b, "U2", "1", {14'000'000, 15'000'000}, 0, n);
    add_keepout(b, 11'800'000, 2'000'000, 12'200'000, 28'000'000, both);
    auto opt_win = opt;
    opt_win.rip_up = true;  // Pass 0 tries 2 mm + L/4 (3 mm) and 6 mm + L/4 (7 mm) windows only
    check_no_wasted_via_retry(b, r, opt_win);
  }
}

TEST_CASE("via_retry rescues a connection whose strict search hits max_expansions on a crowded layer", "[route][via_retry]") {
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 20'000'000, 20'000'000);
  const auto n_busy = add_net(b, "N_BUSY");
  const auto n_main = add_net(b, "N_MAIN");

  // Shorter net routes cleanly on F.Cu so F.Cu is the busiest routed layer.
  add_smd_pad(b, "B1", "1", {2'000'000, 2'000'000}, 0, n_busy);
  add_smd_pad(b, "B2", "1", {2'000'000, 4'000'000}, 0, n_busy);
  // Opposite-layer pads require 1 via; high via_cost_mm makes F.Cu flood hit max_expansions until via_retry cuts via price 4x.
  add_smd_pad(b, "M1", "1", {10'000'000, 10'000'000}, 0, n_main);
  add_smd_pad(b, "M2", "1", {13'000'000, 10'000'000}, 1, n_main);

  route::RouterOptions opt;
  opt.pitch = 100'000;
  opt.bend_states = false;
  opt.field_heuristic = false;
  opt.reach_check = 0;
  opt.via_cost_mm = 20.0;
  opt.max_expansions = 2'000;
  opt.rip_up = false;
  opt.optimize = false;
  opt.max_restarts = 0;
  opt.work_budget = 25'000;
  opt.time_limit_s = 60;
  opt.gpu_device = -1;

  opt.via_retry = false;
  const auto res_off = route::Router(b, r, opt).run();
  CHECK(res_off.connections == 2);
  CHECK(res_off.routed == 1);
  CHECK(res_off.via_retried == 0);

  opt.via_retry = true;
  const auto res_on = route::Router(b, r, opt).run();
  CHECK(res_on.connections == 2);
  CHECK(res_on.routed == 2);
  CHECK(res_on.via_retried == 1);
  CHECK(res_on.vias.size() == 1);
  CHECK(res_on.failures.empty());
  CHECK(drc_errors(b, r, res_on) == 0);

  const auto r_exact = make_uncached_rules();
  model::Board b_check = b;
  REQUIRE(route::Obstacles(b_check, r_exact).needs_exact_routing());
  const auto res_exact = route::Router(b, r_exact, opt).run();
  CHECK(res_exact.routed == 2);
  CHECK(res_exact.via_retried == 1);
  REQUIRE(res_exact.tracks.size() == res_on.tracks.size());
  for (std::size_t i = 0; i < res_on.tracks.size(); ++i) {
    CHECK(res_exact.tracks[i].a == res_on.tracks[i].a);
    CHECK(res_exact.tracks[i].b == res_on.tracks[i].b);
    CHECK(res_exact.tracks[i].layer == res_on.tracks[i].layer);
    CHECK(res_exact.tracks[i].width == res_on.tracks[i].width);
  }
  REQUIRE(res_exact.vias.size() == res_on.vias.size());
  for (std::size_t i = 0; i < res_on.vias.size(); ++i) {
    CHECK(res_exact.vias[i].pos == res_on.vias[i].pos);
  }
  CHECK(drc_errors(b, r_exact, res_exact) == 0);
}
