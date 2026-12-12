// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include "drc/fab_presets.hpp"
#include "model/board.hpp"
#include "model/rules.hpp"

namespace {

using namespace tmk;

model::Board make_simple_board(double track_w_mm) {
  model::Board b;
  b.layers = {
      {0, "F.Cu", "F.Cu", "signal", "", 0},
      {31, "B.Cu", "B.Cu", "signal", "", 1},
  };
  b.copper = {0, 1};
  b.nets = {{0, ""}, {1, "SIG"}};
  b.net_index["SIG"] = 1;
  const Coord w = mm_to_nm(30), h = mm_to_nm(20);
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

  model::Footprint fp;
  fp.reference = "U1";
  fp.lib_id = "Test:FP";
  fp.pos = {mm_to_nm(10), mm_to_nm(10)};
  b.footprints.push_back(fp);

  auto add_pad = [&](const std::string& num, double x_mm, double y_mm) {
    const int pi = static_cast<int>(b.pads.size());
    model::Pad p;
    p.footprint = 0;
    p.number = num;
    p.type = model::PadType::Smd;
    p.shape = model::PadShape::Rect;
    p.pos = {mm_to_nm(x_mm), mm_to_nm(y_mm)};
    p.size_x = mm_to_nm(0.8);
    p.size_y = mm_to_nm(0.8);
    p.copper = model::layer_bit(0);
    p.layers = {"F.Cu"};
    p.net = 1;
    b.pads.push_back(p);
    b.footprints[0].pads.push_back(pi);
  };
  add_pad("1", 5, 10);
  add_pad("2", 15, 10);

  model::Track t;
  t.a = {mm_to_nm(5), mm_to_nm(10)};
  t.b = {mm_to_nm(15), mm_to_nm(10)};
  t.width = mm_to_nm(track_w_mm);
  t.layer = 0;
  t.net = 1;
  b.tracks.push_back(t);
  return b;
}

}  // namespace

TEST_CASE("fab preset lookup and rule floor application preserves stricter board rules", "[drc][fab_presets]") {
  CHECK(drc::all_fab_presets().size() >= 8);
  const auto* jlc2 = drc::find_fab_preset("JLCPCB-2L");
  REQUIRE(jlc2 != nullptr);
  CHECK(jlc2->min_track_width == 127'000);
  CHECK(drc::find_fab_preset("nonexistent-fab") == nullptr);

  model::DesignRules base;
  base.minimums.track_width = 90'000;
  base.minimums.clearance = 250'000;  // already stricter than jlcpcb-2l's 127 um
  model::NetClass def;
  def.name = "Default";
  def.track_width = 100'000;
  def.clearance = 300'000;
  def.via_diameter = 400'000;
  def.via_drill = 200'000;
  base.classes = {def};

  const auto applied = drc::apply_fab_preset(base, *jlc2);
  CHECK(applied.minimums.track_width == 127'000);
  CHECK(applied.minimums.clearance == 250'000);  // stricter preserved
  CHECK(applied.classes[0].track_width == 127'000);
  CHECK(applied.classes[0].clearance == 300'000);
  CHECK(applied.classes[0].via_diameter == 500'000);
  CHECK(applied.classes[0].via_drill == 300'000);
}

TEST_CASE("check_fab_dfm flags under-spec track on pcbway-std and passes on jlcpcb-4l", "[drc][fab_presets]") {
  const auto b = make_simple_board(0.10);  // 0.10 mm track
  model::DesignRules base;
  base.minimums.track_width = 90'000;
  base.minimums.clearance = 90'000;
  model::NetClass def;
  def.name = "Default";
  def.track_width = 100'000;
  def.clearance = 90'000;
  base.classes = {def};

  const auto* jlc4 = drc::find_fab_preset("jlcpcb-4l");
  const auto* pcbw = drc::find_fab_preset("pcbway-std");
  REQUIRE(jlc4 != nullptr);
  REQUIRE(pcbw != nullptr);

  const auto pass_rep = drc::check_fab_dfm(b, base, *jlc4);
  CHECK(pass_rep.violations == 0);

  const auto fail_rep = drc::check_fab_dfm(b, base, *pcbw);
  CHECK(fail_rep.violations >= 1);
}
