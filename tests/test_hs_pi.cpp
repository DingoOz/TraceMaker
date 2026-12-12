// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "analysis/crosstalk.hpp"
#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "passes/octilinear.hpp"
#include "passes/power_integrity.hpp"
#include "route/diff_pair.hpp"

namespace {

using namespace tmk;

model::Board make_2layer_board(double w_mm = 40.0, double h_mm = 30.0) {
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

int add_fp(model::Board& b, const std::string& ref, double x_mm, double y_mm) {
  const int fi = static_cast<int>(b.footprints.size());
  model::Footprint fp;
  fp.reference = ref;
  fp.lib_id = "Test:FP";
  fp.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  b.footprints.push_back(std::move(fp));
  return fi;
}

int add_smd_pad(model::Board& b, int fi, const std::string& num, double x_mm, double y_mm, model::NetId net, int layer = 0) {
  const int pi = static_cast<int>(b.pads.size());
  model::Pad p;
  p.footprint = fi;
  p.number = num;
  p.type = model::PadType::Smd;
  p.shape = model::PadShape::Rect;
  p.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  p.size_x = mm_to_nm(0.8);
  p.size_y = mm_to_nm(0.8);
  p.copper = model::layer_bit(layer);
  p.layers = {layer == 0 ? "F.Cu" : "B.Cu"};
  p.net = net;
  b.pads.push_back(p);
  b.footprints[static_cast<std::size_t>(fi)].pads.push_back(pi);
  return pi;
}

model::Track make_track(double x1, double y1, double x2, double y2, double w_mm, int layer, model::NetId net) {
  model::Track t;
  t.a = {mm_to_nm(x1), mm_to_nm(y1)};
  t.b = {mm_to_nm(x2), mm_to_nm(y2)};
  t.width = mm_to_nm(w_mm);
  t.layer = layer;
  t.net = net;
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

TEST_CASE("octilinear cleanup skips delay/length-tuned nets when skip_nets is set", "[passes][octilinear][tuning]") {
  model::Board b = make_2layer_board(30, 20);
  const auto rules = default_rules();
  const auto tuned_net = add_net(b, "CLK_TUNED");
  const auto plain_net = add_net(b, "PLAIN");
  const int u1 = add_fp(b, "U1", 10, 10);
  add_smd_pad(b, u1, "1", 5, 5, tuned_net, 0);
  add_smd_pad(b, u1, "2", 15, 8, tuned_net, 0);
  add_smd_pad(b, u1, "3", 5, 12, plain_net, 0);
  add_smd_pad(b, u1, "4", 15, 15, plain_net, 0);

  std::vector<model::Track> tracks = {
      make_track(5, 5, 15, 8, 0.2, 0, tuned_net),   // off-angle (dx=10, dy=3)
      make_track(5, 12, 15, 15, 0.2, 0, plain_net), // off-angle (dx=10, dy=3)
  };
  passes::OctilinearOptions oo;
  oo.skip_nets = {tuned_net};
  const auto res = passes::octilinear_tracks(b, rules, tracks, {}, oo);
  CHECK(res.off_angle == 1);
  CHECK(res.replaced == 1);
  // Tuned net keeps its exact original single segment; plain net was split into a 2-leg dogleg.
  int tuned_count = 0, plain_count = 0;
  for (const auto& t : tracks) {
    if (t.net == tuned_net) {
      ++tuned_count;
      CHECK(t.a.x == mm_to_nm(5));
      CHECK(t.b.x == mm_to_nm(15));
      CHECK(t.b.y == mm_to_nm(8));
    } else if (t.net == plain_net) {
      ++plain_count;
    }
  }
  CHECK(tuned_count == 1);
  CHECK(plain_count == 2);
}

TEST_CASE("find_pair_stubs detects dangling stubs on differential pairs and ignores pad-terminated routes", "[route][diff_pair][stub]") {
  model::Board b = make_2layer_board(30, 20);
  const auto dp_p = add_net(b, "USB_P");
  const auto dp_n = add_net(b, "USB_N");
  const int u1 = add_fp(b, "U1", 10, 10);
  add_smd_pad(b, u1, "1", 5, 8, dp_p, 0);
  add_smd_pad(b, u1, "2", 5, 10, dp_n, 0);
  add_smd_pad(b, u1, "3", 20, 8, dp_p, 0);
  add_smd_pad(b, u1, "4", 20, 10, dp_n, 0);

  std::vector<model::Track> clean_tracks = {
      make_track(5, 8, 20, 8, 0.2, 0, dp_p),
      make_track(5, 10, 20, 10, 0.2, 0, dp_n),
  };
  CHECK(route::find_pair_stubs(b, clean_tracks, {}, dp_p, dp_n).empty());

  // Add a dangling 1.5 mm stub branching off USB_P at (12, 8).
  std::vector<model::Track> stub_tracks = {
      make_track(5, 8, 12, 8, 0.2, 0, dp_p),
      make_track(12, 8, 20, 8, 0.2, 0, dp_p),
      make_track(12, 8, 12, 6.5, 0.2, 0, dp_p),
      make_track(5, 10, 20, 10, 0.2, 0, dp_n),
  };
  const auto stubs = route::find_pair_stubs(b, stub_tracks, {}, dp_p, dp_n);
  REQUIRE(stubs.size() == 1);
  CHECK(stubs[0].net == dp_p);
  CHECK(stubs[0].tip.x == mm_to_nm(12));
  CHECK(stubs[0].tip.y == mm_to_nm(6.5));
  CHECK(stubs[0].length == mm_to_nm(1.5));
}

TEST_CASE("3W crosstalk audit flags close long parallel runs, ignores coupled diff pairs and wide spacing", "[analysis][crosstalk]") {
  model::Board b = make_2layer_board(40, 30);
  const auto rules = default_rules();
  const auto clk = add_net(b, "CLK");
  const auto sens = add_net(b, "ANALOG_IN");
  const auto far_net = add_net(b, "FAR");
  const auto usb_p = add_net(b, "USB_D+");
  const auto usb_n = add_net(b, "USB_D-");

  // CLK & ANALOG_IN: width 0.2 mm -> 3W = 0.6 mm. Center-to-center 0.5 mm -> edge gap 0.3 mm (< 0.6 mm) for 10 mm -> VIOLATION.
  b.tracks.push_back(make_track(5, 10.0, 15, 10.0, 0.2, 0, clk));
  b.tracks.push_back(make_track(5, 10.5, 15, 10.5, 0.2, 0, sens));
  // FAR is at y=11.5 (edge gap 1.3 mm > 0.6 mm) -> CLEAN.
  b.tracks.push_back(make_track(5, 11.5, 15, 11.5, 0.2, 0, far_net));
  // USB_D+ / USB_D- coupled differential pair at tight 0.2 mm edge gap -> SKIPPED.
  b.tracks.push_back(make_track(5, 20.0, 18, 20.0, 0.2, 0, usb_p));
  b.tracks.push_back(make_track(5, 20.4, 18, 20.4, 0.2, 0, usb_n));

  analysis::CrosstalkOptions xo;
  xo.max_parallel_length = mm_to_nm(5.0);
  const auto rep = analysis::audit_crosstalk(b, rules, {}, xo);
  REQUIRE(rep.findings.size() == 1);
  CHECK(rep.findings[0].net_a == clk);
  CHECK(rep.findings[0].net_b == sens);
  CHECK(rep.findings[0].parallel_length == mm_to_nm(10.0));
  CHECK(rep.findings[0].min_edge_gap == mm_to_nm(0.3));
  CHECK(rep.findings[0].threshold_gap == mm_to_nm(0.6));
}

TEST_CASE("IPC-2221 sizing and parallel power via arrays produce DRC-clean multi-via transitions", "[passes][power_integrity]") {
  // IPC-2221 Section 6.2 check: 3 A on 1 oz external copper with +10 C rise ~ 1.40 mm; internal layer is wider.
  const Coord ext_w = passes::ipc2221_trace_width(3.0, 1.0, 10.0, false);
  const Coord int_w = passes::ipc2221_trace_width(3.0, 1.0, 10.0, true);
  CHECK(nm_to_mm(ext_w) > 1.2);
  CHECK(nm_to_mm(ext_w) < 1.6);
  CHECK(int_w > ext_w);

  const auto spec = passes::parse_net_current_spec("+5V=3.0");
  CHECK(spec.pattern == "+5V");
  CHECK(spec.amps == 3.0);

  model::Board b = make_2layer_board(30, 20);
  const auto rules = default_rules();
  const auto v5 = add_net(b, "+5V");
  const int j1 = add_fp(b, "J1", 5, 10);
  add_smd_pad(b, j1, "1", 5, 10, v5, 0);
  const int u1 = add_fp(b, "U1", 25, 10);
  add_smd_pad(b, u1, "1", 25, 10, v5, 1);

  std::vector<model::Track> tracks = {
      make_track(5, 10, 15, 10, 0.5, 0, v5),
      make_track(15, 10, 25, 10, 0.5, 1, v5),
  };
  std::vector<model::Via> vias = {
      make_via(15, 10, 0.6, 0.3, v5),
  };

  passes::PowerViaOptions pvo;
  pvo.via_current_a = 1.0;
  std::map<model::NetId, double> currents = {{v5, 3.0}};
  const auto pvr = passes::add_power_via_arrays(b, rules, currents, tracks, vias, pvo);
  CHECK(pvr.sites_checked == 1);
  CHECK(pvr.sites_augmented == 1);
  CHECK(pvr.vias_added == 2);
  CHECK(vias.size() == 3);
  CHECK(pvr.stubs_added == 4);

  model::Board check_b = b;
  check_b.tracks.insert(check_b.tracks.end(), tracks.begin(), tracks.end());
  check_b.vias.insert(check_b.vias.end(), vias.begin(), vias.end());
  const auto drc_res = drc::run_drc(check_b, rules);
  CHECK(drc_res.unconnected.empty());
  CHECK(drc_res.violations.empty());
}
