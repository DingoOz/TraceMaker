// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "analysis/layout_rules.hpp"
#include "drc/drc.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"
#include "passes/layout_fixes.hpp"

namespace {

using namespace tmk;

model::Board make_2layer_board(double w_mm = 60.0, double h_mm = 40.0) {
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

int add_fp(model::Board& b, const std::string& ref, const std::string& lib_id, double x_mm, double y_mm) {
  const int fi = static_cast<int>(b.footprints.size());
  model::Footprint fp;
  fp.reference = ref;
  fp.lib_id = lib_id;
  fp.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  b.footprints.push_back(std::move(fp));
  return fi;
}

int add_smd_pad(model::Board& b, int fi, const std::string& num, double x_mm, double y_mm, double sx_mm, double sy_mm, model::NetId net,
                int layer = 0) {
  const int pi = static_cast<int>(b.pads.size());
  model::Pad p;
  p.footprint = fi;
  p.number = num;
  p.type = model::PadType::Smd;
  p.shape = model::PadShape::Rect;
  p.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
  p.size_x = mm_to_nm(sx_mm);
  p.size_y = mm_to_nm(sy_mm);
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

TEST_CASE("layout_rules audits rules #2 through #11 accurately", "[analysis][layout_rules]") {
  model::Board b = make_2layer_board(60, 40);
  const auto rules = default_rules();
  const auto gnd = add_net(b, "GND");
  const auto v33 = add_net(b, "+3V3");
  const auto sw = add_net(b, "SW_NODE");
  const auto clk = add_net(b, "SPI_CLK");
  const auto usb_p = add_net(b, "USB_P");
  const auto usb_n = add_net(b, "USB_N");

  // Multi-layer GND zones without stitching vias -> Rule 7.
  for (int l : {0, 1}) {
    model::Zone z;
    z.net = gnd;
    z.copper = model::layer_bit(l);
    z.layers = {l == 0 ? "F.Cu" : "B.Cu"};
    z.outline = {{{0, 0}, {mm_to_nm(60), 0}, {mm_to_nm(60), mm_to_nm(40)}, {0, mm_to_nm(40)}}};
    b.zones.push_back(z);
  }

  // Rule 3: Antenna footprint without keep-out + separate keep-out violated by a track.
  const int ant = add_fp(b, "AE1", "RF_Module:ESP32-WROOM", 50, 10);
  add_smd_pad(b, ant, "1", 50, 10, 0.8, 0.8, gnd, 0);

  model::Zone ko;
  ko.rule_area = true;
  ko.keepout_tracks = true;
  ko.copper = model::layer_bit(0);
  ko.outline = {{{mm_to_nm(10), mm_to_nm(30)}, {mm_to_nm(15), mm_to_nm(30)}, {mm_to_nm(15), mm_to_nm(35)}, {mm_to_nm(10), mm_to_nm(35)}}};
  b.zones.push_back(ko);
  b.tracks.push_back(make_track(11, 32, 14, 32, 0.2, 0, clk));  // enters keep-out (Rule 3 error)

  // Rule 9 + 11: QFN with exposed thermal pad (bare -> Rule 9) and an SMD pad with via-in-pad (Rule 11).
  const int u1 = add_fp(b, "U1", "Package_DFN_QFN:QFN-16", 20, 20);
  add_smd_pad(b, u1, "1", 18, 19, 0.6, 0.6, v33, 0);
  add_smd_pad(b, u1, "2", 18, 20, 0.6, 0.6, clk, 0);
  add_smd_pad(b, u1, "3", 18, 21, 0.6, 0.6, sw, 0);
  add_smd_pad(b, u1, "EP", 20, 20, 3.0, 3.0, gnd, 0);  // thermal pad with 0 vias -> Rule 9

  b.vias.push_back(make_via(18, 20, 0.5, 0.25, clk));  // VIPPO inside U1.2 -> Rule 11

  // Rule 2: Far decoupling capacitor C1 (> 5 mm from U1 +3V3 pad, and no nearby GND via).
  const int c1 = add_fp(b, "C1", "Capacitor_SMD:C_0603", 35, 20);
  add_smd_pad(b, c1, "1", 34.2, 20, 0.8, 0.8, v33, 0);
  add_smd_pad(b, c1, "2", 35.8, 20, 0.8, 0.8, gnd, 0);

  // Rule 4: Starved +3V3 trace (0.15 mm < 0.40 mm).
  b.tracks.push_back(make_track(18, 19, 34.2, 20, 0.15, 0, v33));

  // Rule 5: Diff pair with dangling stub.
  add_smd_pad(b, u1, "4", 22, 19, 0.6, 0.6, usb_p, 0);
  add_smd_pad(b, u1, "5", 22, 20, 0.6, 0.6, usb_n, 0);
  const int j1 = add_fp(b, "J1", "Conn:USB", 40, 20);
  add_smd_pad(b, j1, "1", 40, 19, 0.8, 0.8, usb_p, 0);
  add_smd_pad(b, j1, "2", 40, 20, 0.8, 0.8, usb_n, 0);
  b.tracks.push_back(make_track(22, 19, 30, 19, 0.2, 0, usb_p));
  b.tracks.push_back(make_track(30, 19, 40, 19, 0.2, 0, usb_p));
  b.tracks.push_back(make_track(30, 19, 30, 17.5, 0.2, 0, usb_p));  // dangling stub!
  b.tracks.push_back(make_track(22, 20, 40, 20, 0.2, 0, usb_n));

  // Rule 6: Switching node connected to L1 with a via.
  const int l1 = add_fp(b, "L1", "Inductor_SMD:L_1210", 25, 25);
  add_smd_pad(b, l1, "1", 25, 25, 1.0, 1.0, sw, 0);
  b.vias.push_back(make_via(25, 25, 0.6, 0.3, sw));

  // Rule 8: High-speed trace SPI_CLK running 0.4 mm from Edge.Cuts (y=0.4 < 1.0 mm).
  b.tracks.push_back(make_track(15, 0.4, 25, 0.4, 0.2, 0, clk));

  analysis::LayoutAuditOptions lao;
  lao.check_plane_splits = false;
  const auto rep = analysis::audit_layout_rules(b, rules, lao);

  for (int r : {2, 3, 4, 5, 6, 7, 8, 9, 10, 11}) {
    INFO("Checking rule #" << r);
    CHECK(rep.counts_by_rule.count(r) == 1);
    CHECK(rep.counts_by_rule.at(r) >= 1);
  }
  CHECK(rep.vippo_count >= 1);
  CHECK(rep.thermal_pads_found == 1);
  CHECK(rep.thermal_pads_with_vias == 0);
  CHECK(rep.test_point_nets_checked >= 2);

  const auto j = analysis::layout_audit_json(rep);
  CHECK(j["findings_count"].get<int>() == static_cast<int>(rep.findings.size()));
}

TEST_CASE("automated decap vias, edge via fence, and thermal via arrays are DRC-clean", "[passes][layout_fixes]") {
  model::Board b = make_2layer_board(30, 25);
  const auto rules = default_rules();
  const auto gnd = add_net(b, "GND");
  const auto v33 = add_net(b, "+3V3");

  // Antenna keep-out on top edge [10..20, 0..3]: edge fence must skip it!
  model::Zone ko;
  ko.rule_area = true;
  ko.keepout_vias = true;
  ko.copper = model::layer_bit(0) | model::layer_bit(1);
  ko.outline = {{{mm_to_nm(10), 0}, {mm_to_nm(20), 0}, {mm_to_nm(20), mm_to_nm(3)}, {mm_to_nm(10), mm_to_nm(3)}}};
  b.zones.push_back(ko);

  // Decap C1 at (8, 7) + QFN thermal pad at (18, 12). Route +3V3 around (never across) GND pads.
  const int c1 = add_fp(b, "C1", "Cap:0603", 8, 7);
  add_smd_pad(b, c1, "1", 7.0, 7, 0.8, 0.8, v33, 0);
  add_smd_pad(b, c1, "2", 9.0, 7, 0.8, 0.8, gnd, 0);

  const int u1 = add_fp(b, "U1", "QFN:16", 18, 12);
  add_smd_pad(b, u1, "1", 15.5, 12, 0.6, 0.6, v33, 0);
  add_smd_pad(b, u1, "2", 20.5, 12, 0.6, 0.6, v33, 0);
  add_smd_pad(b, u1, "3", 18, 14.5, 0.6, 0.6, v33, 0);
  add_smd_pad(b, u1, "EP", 18, 12, 3.0, 3.0, gnd, 0);

  std::vector<model::Track> tracks = {
      make_track(7.0, 7, 7.0, 12, 0.4, 0, v33),
      make_track(7.0, 12, 15.5, 12, 0.4, 0, v33),
      make_track(15.5, 12, 15.5, 14.5, 0.4, 0, v33),
      make_track(15.5, 14.5, 18, 14.5, 0.4, 0, v33),
      make_track(18, 14.5, 20.5, 14.5, 0.4, 0, v33),
      make_track(20.5, 14.5, 20.5, 12, 0.4, 0, v33),
  };
  std::vector<model::Via> vias;

  const auto dv = passes::add_decap_gnd_vias(b, rules, tracks, vias);
  CHECK(dv.decaps_found == 1);
  CHECK(dv.vias_added == 1);
  CHECK(dv.stubs_added == 1);

  const auto tv = passes::add_thermal_via_arrays(b, rules, tracks, vias);
  CHECK(tv.pads_found == 1);
  CHECK(tv.pads_augmented == 1);
  CHECK(tv.vias_added >= 4);

  passes::EdgeFenceOptions efo;
  efo.pitch = mm_to_nm(5.0);
  const auto ef = passes::add_edge_via_fence(b, rules, tracks, vias, efo);
  CHECK(ef.vias_added >= 8);
  CHECK(ef.skipped_keepout >= 1);

  model::Board check_b = b;
  check_b.tracks.insert(check_b.tracks.end(), tracks.begin(), tracks.end());
  check_b.vias.insert(check_b.vias.end(), vias.begin(), vias.end());
  drc::DrcOptions dopt;
  dopt.dangling = false;
  const auto drc_res = drc::run_drc(check_b, rules, dopt);
  CHECK(drc_res.violations.empty());
}

TEST_CASE("layout_rules Rule 5 checks diff-pair via symmetry and GND return vias", "[analysis][layout_rules]") {
  model::Board b = make_2layer_board(40, 30);
  const auto rules = default_rules();
  const auto gnd = add_net(b, "GND");
  const auto usb_p = add_net(b, "USB_P");
  const auto usb_n = add_net(b, "USB_N");

  const int u1 = add_fp(b, "U1", "Package_SO:SOIC-8", 5, 15);
  add_smd_pad(b, u1, "1", 5, 15.0, 0.4, 0.4, usb_p, 0);
  add_smd_pad(b, u1, "2", 5, 15.35, 0.4, 0.4, usb_n, 0);
  const int j1 = add_fp(b, "J1", "Conn:USB", 25, 15);
  add_smd_pad(b, j1, "1", 25, 15.0, 0.4, 0.4, usb_p, 1);
  add_smd_pad(b, j1, "2", 25, 15.35, 0.4, 0.4, usb_n, 1);

  b.tracks.push_back(make_track(5, 15.0, 15, 15.0, 0.2, 0, usb_p));
  b.tracks.push_back(make_track(15, 15.0, 25, 15.0, 0.2, 1, usb_p));
  b.tracks.push_back(make_track(5, 15.35, 15, 15.35, 0.2, 0, usb_n));
  b.tracks.push_back(make_track(15, 15.35, 25, 15.35, 0.2, 1, usb_n));

  // Asymmetric via count (1 vs 0), missing GND return via, plus unconnected layer-change stub on usb_n -> 3 Rule 5 findings.
  b.vias.push_back(make_via(15, 15.0, 0.5, 0.25, usb_p));

  analysis::LayoutAuditOptions lao;
  lao.check_plane_splits = false;
  auto rep1 = analysis::audit_layout_rules(b, rules, lao);
  CHECK(rep1.counts_by_rule[5] == 3);

  // Add symmetric via on usb_n -> 0 asymmetry warnings, 2 missing GND return-via warnings.
  b.vias.push_back(make_via(15, 15.35, 0.5, 0.25, usb_n));
  auto rep2 = analysis::audit_layout_rules(b, rules, lao);
  CHECK(rep2.counts_by_rule[5] == 2);

  // Add a GND return via within 5.08 mm -> clears all Rule 5 warnings.
  b.vias.push_back(make_via(15, 16.5, 0.5, 0.25, gnd));
  auto rep3 = analysis::audit_layout_rules(b, rules, lao);
  CHECK(rep3.counts_by_rule.count(5) == 0);
}
