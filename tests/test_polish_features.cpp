// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <string>
#include <vector>

#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "passes/gloss.hpp"
#include "passes/multichannel.hpp"
#include "route/centerline_stub.hpp"

namespace {

using namespace tmk;

model::Board make_base_2layer_board(double w_mm = 40.0, double h_mm = 30.0) {
  model::Board b;
  b.layers = {
      {0, "F.Cu", "F.Cu", "signal", "", 0},
      {31, "B.Cu", "B.Cu", "signal", "", 1},
  };
  b.copper = {0, 1};
  b.nets = {{0, ""}};
  const Coord w = mm_to_nm(w_mm), h = mm_to_nm(h_mm);
  auto edge = [&](model::Point a, model::Point c) {
    model::Graphic g;
    g.kind = model::Graphic::Kind::Line;
    g.layer = "Edge.Cuts";
    g.a = a;
    g.b = c;
    g.width = mm_to_nm(0.1);
    b.graphics.push_back(g);
  };
  edge({0, 0}, {w, 0});
  edge({w, 0}, {w, h});
  edge({w, h}, {0, h});
  edge({0, h}, {0, 0});
  return b;
}

model::NetId add_net(model::Board& b, const std::string& name) {
  const auto id = static_cast<model::NetId>(b.nets.size());
  b.nets.push_back({id, name});
  b.net_index[name] = id;
  return id;
}

int add_fp(model::Board& b, const std::string& ref, const std::string& lib_id, double x_mm, double y_mm, double angle = 0.0) {
  const int fi = static_cast<int>(b.footprints.size());
  model::Footprint fp;
  fp.reference = ref;
  fp.lib_id = lib_id;
  fp.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  fp.angle = angle;
  b.footprints.push_back(std::move(fp));
  return fi;
}

int add_smd_pad(model::Board& b, int fi, const std::string& num, double x_mm, double y_mm, double sx_mm, double sy_mm, model::NetId net,
                int layer = 0, double angle = 0.0) {
  const int pi = static_cast<int>(b.pads.size());
  model::Pad p;
  p.footprint = fi;
  p.number = num;
  p.type = model::PadType::Smd;
  p.shape = model::PadShape::Rect;
  p.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  p.size_x = mm_to_nm(sx_mm);
  p.size_y = mm_to_nm(sy_mm);
  p.angle = angle;
  p.copper = model::layer_bit(layer);
  p.layers = {layer == 0 ? "F.Cu" : "B.Cu"};
  p.net = net;
  b.pads.push_back(p);
  b.footprints[static_cast<std::size_t>(fi)].pads.push_back(pi);
  return pi;
}

int add_tht_pad(model::Board& b, int fi, const std::string& num, double x_mm, double y_mm, double dia_mm, double drill_mm, model::NetId net) {
  const int pi = static_cast<int>(b.pads.size());
  model::Pad p;
  p.footprint = fi;
  p.number = num;
  p.type = model::PadType::ThruHole;
  p.shape = model::PadShape::Circle;
  p.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  p.size_x = mm_to_nm(dia_mm);
  p.size_y = mm_to_nm(dia_mm);
  p.drill_x = mm_to_nm(drill_mm);
  p.drill_y = mm_to_nm(drill_mm);
  p.copper = (model::LayerMask{1} << b.copper_count()) - 1;
  p.layers = {"F.Cu", "B.Cu"};
  p.net = net;
  b.pads.push_back(p);
  b.footprints[static_cast<std::size_t>(fi)].pads.push_back(pi);
  return pi;
}

model::Track make_track(double x1, double y1, double x2, double y2, double w_mm, int layer, model::NetId net, bool locked = false) {
  model::Track t;
  t.a = {mm_to_nm(x1), mm_to_nm(y1)};
  t.b = {mm_to_nm(x2), mm_to_nm(y2)};
  t.width = mm_to_nm(w_mm);
  t.layer = layer;
  t.net = net;
  t.locked = locked;
  return t;
}

model::Via make_via(double x, double y, double size_mm, double drill_mm, model::NetId net) {
  model::Via v;
  v.pos = {mm_to_nm(x), mm_to_nm(y)};
  v.size = mm_to_nm(size_mm);
  v.drill = mm_to_nm(drill_mm);
  v.layer_top = 0;
  v.layer_bottom = 1;
  v.type = model::ViaType::Through;
  v.net = net;
  return v;
}

model::DesignRules default_rules() {
  model::DesignRules r;
  r.minimums.clearance = mm_to_nm(0.15);
  r.minimums.track_width = mm_to_nm(0.15);
  r.minimums.via_diameter = mm_to_nm(0.5);
  r.minimums.through_hole_diameter = mm_to_nm(0.25);
  r.minimums.copper_edge_clearance = mm_to_nm(0.3);
  model::NetClass def;
  def.name = "Default";
  def.clearance = mm_to_nm(0.15);
  def.track_width = mm_to_nm(0.2);
  def.via_diameter = mm_to_nm(0.6);
  def.via_drill = mm_to_nm(0.3);
  r.classes = {def};
  return r;
}

}  // namespace

TEST_CASE("gloss removes redundant via pairs, THT-pad vias, merges collinear segments, and centers tracks", "[passes][gloss]") {
  model::Board b = make_base_2layer_board(40, 30);
  const auto rules = default_rules();
  const auto n1 = add_net(b, "SIG1");
  const auto n2 = add_net(b, "SIG2");
  const auto n_obs = add_net(b, "OBS");

  const int u1 = add_fp(b, "U1", "Pkg:Test", 5, 10);
  add_smd_pad(b, u1, "1", 5, 10, 0.8, 0.8, n1, 0);
  add_tht_pad(b, u1, "2", 5, 20, 1.4, 0.7, n2);
  add_smd_pad(b, u1, "3", 12, 10.6, 0.4, 0.4, n_obs, 0);
  const int u2 = add_fp(b, "U2", "Pkg:Test", 30, 10);
  add_smd_pad(b, u2, "1", 30, 10, 0.8, 0.8, n1, 0);
  add_smd_pad(b, u2, "2", 30, 20, 0.8, 0.8, n2, 1);
  add_smd_pad(b, u2, "3", 23, 10.6, 0.4, 0.4, n_obs, 0);

  b.tracks.push_back(make_track(12, 10.6, 23, 10.6, 0.2, 0, n_obs, true));

  std::vector<model::Track> tracks = {
      make_track(5, 10, 10, 10, 0.2, 0, n1),
      make_track(10, 10, 15, 10, 0.2, 1, n1),
      make_track(15, 10, 25, 10, 0.2, 1, n1),
      make_track(25, 10, 30, 10, 0.2, 0, n1),
      make_track(5, 20, 10, 20, 0.2, 0, n2),
      make_track(10, 20, 30, 20, 0.2, 1, n2),
  };
  std::vector<model::Via> vias = {
      make_via(10, 10, 0.6, 0.3, n1),
      make_via(25, 10, 0.6, 0.3, n1),
      make_via(10, 20, 0.6, 0.3, n2),
  };

  passes::GlossOptions go;
  const auto gr = passes::gloss_routes(b, rules, tracks, vias, go);
  CHECK(gr.vias_removed == 3);
  CHECK(vias.empty());
  CHECK(gr.segments_merged >= 2);

  model::Board check_b = b;
  check_b.tracks.insert(check_b.tracks.end(), tracks.begin(), tracks.end());
  check_b.vias.insert(check_b.vias.end(), vias.begin(), vias.end());
  const auto drc_res = drc::run_drc(check_b, rules);
  CHECK(drc_res.unconnected.empty());
  CHECK(drc_res.violations.empty());

  // Channel centering test: U-shaped detour on SIG3 hugging an obstacle at y=5.55 mm in an open channel.
  model::Board b2 = make_base_2layer_board(30, 20);
  const auto n3 = add_net(b2, "SIG3");
  const auto n4 = add_net(b2, "WALL");
  const int fp3 = add_fp(b2, "J1", "Conn:2", 5, 10);
  add_smd_pad(b2, fp3, "1", 5, 10, 0.8, 0.8, n3, 0);
  add_smd_pad(b2, fp3, "2", 25, 10, 0.8, 0.8, n3, 0);
  b2.tracks.push_back(make_track(8, 5.55, 22, 5.55, 0.2, 0, n4, true));
  std::vector<model::Track> t2 = {
      make_track(5, 10, 10, 10, 0.2, 0, n3),
      make_track(10, 10, 10, 6.0, 0.2, 0, n3),
      make_track(10, 6.0, 20, 6.0, 0.2, 0, n3),
      make_track(20, 6.0, 20, 10, 0.2, 0, n3),
      make_track(20, 10, 25, 10, 0.2, 0, n3),
  };
  std::vector<model::Via> v2;
  const auto gr2 = passes::gloss_routes(b2, rules, t2, v2, go);
  CHECK(gr2.tracks_centered >= 1);
  bool moved_away = false;
  for (const auto& seg : t2)
    if (seg.a.y == seg.b.y && seg.a.x == mm_to_nm(10) && seg.b.x == mm_to_nm(20) && seg.a.y > mm_to_nm(6.1)) moved_away = true;
  CHECK(moved_away);
}

TEST_CASE("centerline escape stubs detect zero-slack fine-pitch SMD pads and emit DRC-clean stubs", "[route][centerline]") {
  model::Board b = make_base_2layer_board(30, 30);
  auto rules = default_rules();
  rules.minimums.clearance = mm_to_nm(0.12);
  rules.minimums.track_width = mm_to_nm(0.12);
  rules.classes[0].clearance = mm_to_nm(0.12);
  rules.classes[0].track_width = mm_to_nm(0.12);

  const auto n_left = add_net(b, "L");
  const auto n_mid = add_net(b, "MID");
  const auto n_right = add_net(b, "R");

  const int qfn = add_fp(b, "U1", "QFN:Fine", 15, 10);
  add_smd_pad(b, qfn, "1", 14.62, 13.0, 0.22, 0.8, n_left, 0);
  add_smd_pad(b, qfn, "2", 15.00, 13.0, 0.22, 0.8, n_mid, 0);
  add_smd_pad(b, qfn, "3", 15.38, 13.0, 0.22, 0.8, n_right, 0);
  const int dst = add_fp(b, "J1", "Conn:3", 15, 22);
  add_smd_pad(b, dst, "1", 13.0, 22.0, 0.6, 0.6, n_left, 0);
  add_smd_pad(b, dst, "2", 15.0, 22.0, 0.6, 0.6, n_mid, 0);
  add_smd_pad(b, dst, "3", 17.0, 22.0, 0.6, 0.6, n_right, 0);

  route::CenterlineStubOptions opt;
  opt.pitch = mm_to_nm(0.24);
  const auto res = route::plan_centerline_stubs(b, rules, opt);
  CHECK(res.tight_pads >= 1);
  CHECK(res.stubs_placed >= 1);

  model::Board check_b = b;
  for (const auto& s : res.stubs) {
    CHECK(s.a.x == s.b.x);
    CHECK(s.b.y > s.a.y);
    check_b.tracks.push_back(s);
  }
  drc::DrcOptions dopt;
  dopt.dangling = false;  // stubs terminate in open space until the router connects them
  const auto drc_res = drc::run_drc(check_b, rules, dopt);
  CHECK(drc_res.violations.empty());
}

TEST_CASE("repeated-channel detection and DRC-checked copper replication works across translation and rotation", "[passes][multichannel]") {
  model::Board b = make_base_2layer_board(50, 40);
  const auto rules = default_rules();
  const auto gnd = add_net(b, "GND");
  const auto ch0_a = add_net(b, "CH0_A");
  const auto ch1_a = add_net(b, "CH1_A");
  const auto ch2_a = add_net(b, "CH2_A");

  const int r0 = add_fp(b, "R1", "R:0603", 10, 10, 0);
  add_smd_pad(b, r0, "1", 9.2, 10, 0.8, 0.8, gnd);
  add_smd_pad(b, r0, "2", 10.8, 10, 0.8, 0.8, ch0_a);
  const int c0 = add_fp(b, "C1", "C:0603", 15, 10, 0);
  add_smd_pad(b, c0, "1", 14.2, 10, 0.8, 0.8, ch0_a);
  add_smd_pad(b, c0, "2", 15.8, 10, 0.8, 0.8, gnd);

  const int r1 = add_fp(b, "R2", "R:0603", 10, 20, 0);
  add_smd_pad(b, r1, "1", 9.2, 20, 0.8, 0.8, gnd);
  add_smd_pad(b, r1, "2", 10.8, 20, 0.8, 0.8, ch1_a);
  const int c1 = add_fp(b, "C2", "C:0603", 15, 20, 0);
  add_smd_pad(b, c1, "1", 14.2, 20, 0.8, 0.8, ch1_a);
  add_smd_pad(b, c1, "2", 15.8, 20, 0.8, 0.8, gnd);

  const int r2 = add_fp(b, "R3", "R:0603", 35, 25, 90);
  add_smd_pad(b, r2, "1", 35, 25.8, 0.8, 0.8, gnd, 0, 90);
  add_smd_pad(b, r2, "2", 35, 24.2, 0.8, 0.8, ch2_a, 0, 90);
  const int c2 = add_fp(b, "C3", "C:0603", 35, 20, 90);
  add_smd_pad(b, c2, "1", 35, 20.8, 0.8, 0.8, ch2_a, 0, 90);
  add_smd_pad(b, c2, "2", 35, 19.2, 0.8, 0.8, gnd, 0, 90);

  passes::MultiChannelOptions mco;
  mco.max_local_net_pads = 4;
  const auto groups = passes::detect_repeated_channels(b, mco);
  REQUIRE(groups.size() == 1);
  REQUIRE(groups[0].replicas.size() == 2);

  std::vector<model::Track> tmpl_tracks = {
      make_track(10.8, 10.0, 14.2, 10.0, 0.25, 0, ch0_a),
  };
  std::vector<model::Via> tmpl_vias;
  std::vector<model::Track> out_tracks;
  std::vector<model::Via> out_vias;

  const auto rr = passes::replicate_channel_copper(b, rules, groups, tmpl_tracks, tmpl_vias, out_tracks, out_vias);
  CHECK(rr.nets_replicated == 2);
  CHECK(rr.nets_skipped_drc == 0);
  CHECK(out_tracks.size() == 2);

  model::Board check_b = b;
  check_b.tracks.insert(check_b.tracks.end(), tmpl_tracks.begin(), tmpl_tracks.end());
  check_b.tracks.insert(check_b.tracks.end(), out_tracks.begin(), out_tracks.end());
  drc::DrcOptions dopt;
  dopt.dangling = false;  // stubs terminate in open space until the router connects them
  const auto drc_res = drc::run_drc(check_b, rules, dopt);
  CHECK(drc_res.violations.empty());
}
