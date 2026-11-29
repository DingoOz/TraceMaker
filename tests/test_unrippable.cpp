// SPDX-License-Identifier: GPL-3.0-or-later
// Unrippable routed copper (protected nets, buses, bundle lanes, active transactions, rip-capped connections)
// is blocked during negotiated A* search rather than crossed and rejected at commit.
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <string>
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
  nc.track_width = 250'000;
  nc.clearance = 200'000;
  nc.via_diameter = 600'000;
  nc.via_drill = 300'000;
  r.classes.push_back(nc);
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

void add_smd_pad(model::Board& b, const std::string& ref, const std::string& num, geom::Point pos, int layer, model::NetId net) {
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
  p.size_x = 600'000;
  p.size_y = 600'000;
  p.net = net;
  p.copper = model::layer_bit(layer);
  p.layers = {layer == 0 ? "F.Cu" : "B.Cu"};
  p.footprint = fpi;
  const int pi = static_cast<int>(b.pads.size());
  b.pads.push_back(p);
  fp.pads.push_back(pi);
  b.footprints.push_back(fp);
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

TEST_CASE("Obstacles::ScopedUnrippable blocks unrippable routed owners in soft mode", "[route][unrippable]") {
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 20'000'000, 20'000'000);
  const auto n0 = add_net(b, "N0");
  const auto n1 = add_net(b, "N1");
  const auto n2 = add_net(b, "N2");
  route::Obstacles obs(b, r);

  // Routed track for owner 0 on F.Cu at y = 5 mm, and routed via for owner 0 at (10, 5).
  b.tracks.push_back(model::Track{{2'000'000, 5'000'000}, {18'000'000, 5'000'000}, 250'000, 0, n0, false, sexpr::kNoNode});
  obs.add_track(0, 0);
  b.vias.push_back(model::Via{{10'000'000, 5'000'000}, 600'000, 300'000, 0, 1, model::ViaType::Through, n0, false, sexpr::kNoNode});
  obs.add_via(0, 0);

  // Routed track for owner 1 on F.Cu at y = 12 mm.
  b.tracks.push_back(model::Track{{2'000'000, 12'000'000}, {18'000'000, 12'000'000}, 250'000, 0, n1, false, sexpr::kNoNode});
  obs.add_track(1, 1);

  const geom::Shape d0 = geom::Shape::point({6'000'000, 5'000'000}, 125'000);
  const geom::Shape d1 = geom::Shape::point({6'000'000, 12'000'000}, 125'000);
  const geom::Shape v0 = geom::Shape::point({10'000'000, 5'000'000}, 300'000);

  // Without an unrippable mask, both routed owners are rippable (1) in soft mode.
  CHECK(obs.disk_state({6'000'000, 5'000'000}, 0, 125'000, n2, 0, true) == 1);
  CHECK(obs.segment_state({6'000'000, 3'000'000}, {6'000'000, 7'000'000}, 0, 250'000, n2, true) == 1);
  CHECK(obs.routed_state(d0, 0, n2, drc::ItemKind::Track, true, nullptr) == 1);
  CHECK(obs.routed_via_state(v0, model::layer_bit(0) | model::layer_bit(1), n2, true, 150'000) == 1);
  CHECK(obs.routed_state(d1, 0, n2, drc::ItemKind::Track, true, nullptr) == 1);

  // Marking owner 0 unrippable makes it blocked (2) in soft mode while owner 1 remains rippable (1).
  const std::vector<std::uint8_t> mask{1, 0};
  {
    const route::Obstacles::ScopedUnrippable guard(obs, &mask);
    CHECK(obs.disk_state({6'000'000, 5'000'000}, 0, 125'000, n2, 0, true) == 2);
    CHECK(obs.segment_state({6'000'000, 3'000'000}, {6'000'000, 7'000'000}, 0, 250'000, n2, true) == 2);
    CHECK(obs.via_state({10'000'000, 5'000'000}, 600'000, 300'000, n2, 0, true) == 2);
    CHECK(obs.routed_state(d0, 0, n2, drc::ItemKind::Track, true, nullptr) == 2);
    CHECK(obs.routed_via_state(v0, model::layer_bit(0) | model::layer_bit(1), n2, true, 150'000) == 2);
    CHECK(obs.routed_state(d1, 0, n2, drc::ItemKind::Track, true, nullptr) == 1);
    CHECK(obs.disk_state({6'000'000, 12'000'000}, 0, 125'000, n2, 0, true) == 1);
  }

  // Guard restores previous mask on scope exit.
  CHECK(obs.routed_state(d0, 0, n2, drc::ItemKind::Track, true, nullptr) == 1);
}

TEST_CASE("negotiated search routes around protected --first-nets copper instead of rejecting at commit", "[route][unrippable]") {
  // Narrow corridor (x in [0, 8] mm, y in [0, 12] mm) on 2 layers:
  // - FIRST spans wall-to-wall across F.Cu at y = 6 mm (protected by --first-nets).
  // - WALL spans wall-to-wall across B.Cu at y = 6 mm (normal rippable net, routed in pass 0).
  // - CROSS connects F.Cu pads at (4, 2) and (4, 10) (routed last in pass 0: blocked on both layers strictly).
  // With dear vias (8 mm) vs cheap crossing (1 mm), a soft A* that ignores protection crosses FIRST on F.Cu
  // and fails at commit; treating FIRST as blocked makes A* hop to B.Cu, rip WALL, and route 3/3 cleanly.
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 8'000'000, 12'000'000);
  const auto n_first = add_net(b, "FIRST");
  const auto n_wall = add_net(b, "WALL");
  const auto n_cross = add_net(b, "CROSS");

  // FIRST: length 6.6 mm (near both left and right edges so no trace fits around its ends on F.Cu).
  add_smd_pad(b, "F1", "1", {700'000, 6'000'000}, 0, n_first);
  add_smd_pad(b, "F2", "1", {7'300'000, 6'000'000}, 0, n_first);

  // WALL: length 6.6 mm on B.Cu (shorter than CROSS, so routed before CROSS in shortest-first pass 0).
  add_smd_pad(b, "W1", "1", {700'000, 6'000'000}, 1, n_wall);
  add_smd_pad(b, "W2", "1", {7'300'000, 6'000'000}, 1, n_wall);

  // CROSS: length 8.0 mm on F.Cu across y = 6 mm.
  add_smd_pad(b, "C1", "1", {4'000'000, 2'000'000}, 0, n_cross);
  add_smd_pad(b, "C2", "1", {4'000'000, 10'000'000}, 0, n_cross);

  route::RouterOptions opt;
  opt.work_budget = 2'000'000;
  opt.time_limit_s = 300;
  opt.gpu_device = -1;
  opt.first_nets = {"FIRST"};
  opt.via_cost_mm = 8.0;   // far dearer than soft_cost_mm (1.0), so unprotected search crosses FIRST on F.Cu
  opt.soft_cost_mm = 1.0;
  opt.via_retry = false;
  opt.max_restarts = 0;    // must succeed via negotiation without relying on a restart
  opt.optimize = false;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 3);
  CHECK(res.routed == 3);
  CHECK(res.failures.empty());
  CHECK(drc_errors(b, r, res) == 0);
}

TEST_CASE("negotiated search routes around rip-capped copper instead of failing with rip_limit", "[route][unrippable]") {
  // Two horizontal walls (CAP on F.Cu, WALL on B.Cu) and two vertical crossings (CROSS_A, CROSS_B on F.Cu)
  // with max_rips_per_connection = 1 and dear vias (8 mm). Once CAP is ripped once (rips == rip_cap) and
  // re-routed on F.Cu, a soft search that ignores rip_cap keeps crossing CAP and failing at commit with
  // "would rip a connection already ripped too often". Blocking rip-capped copper in A* forces the crossings
  // onto B.Cu (ripping WALL, which still has rips == 0) so every connection completes cleanly.
  const auto r = make_rules();
  auto b = make_two_layer_board(0, 0, 8'000'000, 12'000'000);
  const auto n_cap = add_net(b, "CAP");
  const auto n_wall = add_net(b, "WALL");
  const auto n_ca = add_net(b, "CROSS_A");
  const auto n_cb = add_net(b, "CROSS_B");

  add_smd_pad(b, "P1", "1", {700'000, 6'000'000}, 0, n_cap);
  add_smd_pad(b, "P2", "1", {7'300'000, 6'000'000}, 0, n_cap);
  add_smd_pad(b, "W1", "1", {700'000, 6'000'000}, 1, n_wall);
  add_smd_pad(b, "W2", "1", {7'300'000, 6'000'000}, 1, n_wall);
  add_smd_pad(b, "A1", "1", {3'000'000, 2'000'000}, 0, n_ca);
  add_smd_pad(b, "A2", "1", {3'000'000, 10'000'000}, 0, n_ca);
  add_smd_pad(b, "B1", "1", {5'000'000, 2'000'000}, 0, n_cb);
  add_smd_pad(b, "B2", "1", {5'000'000, 10'000'000}, 0, n_cb);

  route::RouterOptions opt;
  opt.work_budget = 4'000'000;
  opt.time_limit_s = 300;
  opt.gpu_device = -1;
  opt.max_rips_per_connection = 1;
  opt.via_cost_mm = 8.0;
  opt.soft_cost_mm = 1.0;
  opt.via_retry = false;
  opt.max_restarts = 0;
  opt.optimize = false;

  const auto res = route::Router(b, r, opt).run();
  CHECK(res.connections == 4);
  CHECK(res.routed == 4);
  CHECK(res.failures.empty());
  CHECK(drc_errors(b, r, res) == 0);
}
