// SPDX-License-Identifier: GPL-3.0-or-later
// Custom-rule routing and DRC (doc 05 §27): disallow, physical hole clearance and via-only keepouts.
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "core/platform.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <fstream>
#include <initializer_list>
#include <string>
#include <tuple>
#include <utility>

#include "drc/drc.hpp"
#include "drc/rule_engine.hpp"
#include "io/kicad/board_reader.hpp"
#include "io/kicad/project_reader.hpp"
#include "route/lazy_codes.hpp"
#include "route/obstacles.hpp"
#include "route/router.hpp"

using namespace tmk;
namespace fs = std::filesystem;

namespace {

// Four layers, 20 x 10 mm; SIG and GND each connect 1 mm F.Cu pads at x = 4 (R1) and x = 16 (R2).
// `extra` adds keepouts or copper inside the board.
std::string board_text(const std::string& extra) {
  auto fp = [](const char* ref, double x) {
    return std::string("  (footprint \"R\" (layer \"F.Cu\") (at ") + std::to_string(x) + " 5)\n" +
           "    (property \"Reference\" \"" + ref + "\" (at 0 0) (layer \"F.SilkS\"))\n" +
           "    (pad \"1\" smd rect (at 0 -2) (size 1 1) (layers \"F.Cu\") (net 1 \"SIG\"))\n" +
           "    (pad \"2\" smd rect (at 0 2) (size 1 1) (layers \"F.Cu\") (net 2 \"GND\"))\n  )\n";
  };
  return "(kicad_pcb (version 20240108) (generator \"pcbnew\")\n"
         "  (layers (0 \"F.Cu\" signal) (1 \"In1.Cu\" signal) (2 \"In2.Cu\" signal) (31 \"B.Cu\" signal) (37 \"F.SilkS\" user)\n"
         "    (44 \"Edge.Cuts\" user))\n"
         "  (net 0 \"\") (net 1 \"SIG\") (net 2 \"GND\")\n" +
         fp("R1", 4) + fp("R2", 16) +
         "  (gr_rect (start 0 0) (end 20 10) (layer \"Edge.Cuts\") (stroke (width 0.1) (type solid)))\n" + extra + ")\n";
}

// A keepout on the outer layers across the middle (x 9..11): connections must cross it on an inner layer.
const char* kOuterWall =
    "  (zone (net 0) (net_name \"\") (layers \"F.Cu\" \"B.Cu\") (name \"wall\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
    "    (min_thickness 0.25) (keepout (tracks not_allowed) (vias not_allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
    "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 9 0) (xy 11 0) (xy 11 10) (xy 9 10))))\n";

const char* kInnerGndOnly =
    "(version 1)\n(rule \"inner GND only\" (layer inner) (condition \"A.NetName != 'GND'\") (constraint disallow track))\n";

struct Files {
  fs::path dir, pcb;
  Files(const std::string& name, const std::string& board, const std::string& dru) {
    // Per process: several builds may run their tests at the same time.
    dir = fs::temp_directory_path() / ("tmk_design_rules_" + name + "_" + std::to_string(tmk::platform::current_pid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    pcb = dir / "b.kicad_pcb";
    std::ofstream(pcb) << board;
    if (!dru.empty()) std::ofstream(dir / "b.kicad_dru") << dru;
  }
  ~Files() { fs::remove_all(dir); }
};

route::RouteResult route_board(const Files& f) {
  const auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::RouterOptions o;
  o.work_budget = 2'000'000;
  o.gpu_device = -1;
  o.time_limit_s = 600;
  return route::Router(lb.board, rules, o).run();
}

bool has_track(const route::RouteResult& r, model::NetId net, bool inner) {
  for (const auto& t : r.tracks)
    if (t.net == net && (t.layer == 1 || t.layer == 2) == inner) return true;
  return false;
}

}  // namespace

TEST_CASE("project rules retain KiCad 10 defaults key by key", "[rules][io]") {
  const Files f("defaults", board_text(
      "  (segment (start 4 3) (end 16 3) (width 0.15) (layer \"F.Cu\") (net 1))\n"
      "  (segment (start 4 7) (end 16 7) (width 0.2) (layer \"F.Cu\") (net 2))\n"
      "  (via (at 7 5) (size 0.4) (drill 0.3) (layers \"F.Cu\" \"B.Cu\") (net 1))\n"
      "  (via (at 12 5) (size 0.5) (drill 0.3) (layers \"F.Cu\" \"B.Cu\") (net 1))\n"), "");
  const auto lb = io::read_board_file(f.pcb.string());
  auto check_defaults = [&](const model::DesignRules& r) {
    const auto& m = r.minimums;
    CHECK(m.clearance == 0);
    CHECK(m.track_width == 200'000);
    CHECK(m.connection_width == 0);
    CHECK(m.via_diameter == 500'000);
    CHECK(m.via_annular_width == 100'000);
    CHECK(m.through_hole_diameter == 300'000);
    CHECK(m.microvia_diameter == 200'000);
    CHECK(m.microvia_drill == 100'000);
    CHECK(m.hole_clearance == 250'000);
    CHECK(m.hole_to_hole == 250'000);
    CHECK(m.copper_edge_clearance == 500'000);
    CHECK(m.silk_clearance == 0);
    CHECK(m.solder_mask_to_copper_clearance == 0);
    CHECK(m.solder_mask_min_width == 0);
    CHECK_FALSE(m.allow_blind_buried_vias);
    CHECK_FALSE(m.allow_microvias);
    const auto& nc = r.default_class();
    CHECK(nc.clearance == 200'000);
    CHECK(nc.track_width == 200'000);
    CHECK(nc.via_diameter == 600'000);
    CHECK(nc.via_drill == 300'000);
    CHECK(nc.uvia_diameter == 300'000);
    CHECK(nc.uvia_drill == 100'000);
    CHECK(nc.diff_pair_width == 200'000);
    CHECK(nc.diff_pair_gap == 250'000);
    CHECK(nc.diff_pair_via_gap == 250'000);
    const auto counts = drc::run_drc(lb.board, r).counts();
    REQUIRE(counts.contains("track_width"));
    CHECK(counts.at("track_width") == 1);  // 0.15 mm fails, the 0.2 mm boundary is legal.
    REQUIRE(counts.contains("via_diameter"));
    CHECK(counts.at("via_diameter") == 1);  // 0.4 mm fails, 0.5 mm is legal.
  };
  check_defaults(io::read_design_rules(f.pcb.string()));
  const auto pro = f.dir / "b.kicad_pro";
  for (const char* project : {
           "{}",
           R"({"board":{"design_settings":{"rules":{"min_clearance":0}}}})",
           R"({"board":{"design_settings":{"rules":{"min_track_width":null,"min_via_diameter":null}}},"net_settings":{"classes":[{"name":"Default"}]}})"}) {
    std::ofstream(pro) << project;
    check_defaults(io::read_design_rules(f.pcb.string()));
  }
  std::ofstream(pro) << R"({"board":{"design_settings":{"rules":{"min_track_width":0.12,"min_via_diameter":0,"min_hole_clearance":0.15}}},"net_settings":{"classes":[{"name":"Default","track_width":0.17}]}})";
  const auto custom = io::read_design_rules(f.pcb.string());
  CHECK(custom.minimums.track_width == 120'000);
  CHECK(custom.minimums.via_diameter == 0);  // Explicit zero is a rule, not an absent key.
  CHECK(custom.minimums.hole_clearance == 150'000);
  CHECK(custom.minimums.through_hole_diameter == 300'000);
  CHECK(custom.default_class().track_width == 170'000);
  const auto counts = drc::run_drc(lb.board, custom).counts();
  CHECK_FALSE(counts.contains("track_width"));
  CHECK_FALSE(counts.contains("via_diameter"));
}

TEST_CASE("legacy design settings suppress project board settings like KiCad migration", "[rules][io]") {
  const Files f("legacy_defaults", board_text(
      "(setup (clearance_min 0.09) (trace_min 0.11) (via_min_size 0.45) (via_min_annulus 0.08)\n"
      "  (through_hole_min 0.21) (hole_to_hole_min 0.22) (uvia_min_size 0.15)\n"
      "  (uvia_min_drill 0.08) (defaults (edge_clearance 0.3)) (solder_mask_min_width 0.07)\n"
      "  (blind_buried_vias_allowed yes) (uvias_allowed yes))\n"
      "(net_class \"Default\" \"\" (clearance 0.12) (trace_width 0.15) (via_dia 0.55) (via_drill 0.2))\n"
      "(segment (start 4 3) (end 16 3) (width 0.15) (layer \"F.Cu\") (net 1))\n"), "");
  const auto lb = io::read_board_file(f.pcb.string());
  auto check_legacy = [&](const model::DesignRules& r) {
    CHECK(r.minimums.clearance == 90'000);
    CHECK(r.minimums.via_annular_width == 80'000);
    CHECK(r.minimums.hole_to_hole == 220'000);
    CHECK(r.minimums.track_width == 110'000);
    CHECK(r.minimums.via_diameter == 450'000);
    CHECK(r.minimums.through_hole_diameter == 210'000);
    CHECK(r.minimums.microvia_diameter == 150'000);
    CHECK(r.minimums.microvia_drill == 80'000);
    CHECK(r.minimums.copper_edge_clearance == 300'000);
    CHECK(r.minimums.solder_mask_min_width == 70'000);
    CHECK(r.minimums.allow_blind_buried_vias);
    CHECK(r.minimums.allow_microvias);
    CHECK(r.default_class().clearance == 120'000);
    CHECK(r.default_class().track_width == 150'000);
    CHECK(r.default_class().via_diameter == 550'000);
    CHECK(r.default_class().via_drill == 200'000);
    CHECK_FALSE(drc::run_drc(lb.board, r).counts().contains("track_width"));
  };
  check_legacy(io::read_design_rules(f.pcb.string()));
  const auto pro = f.dir / "b.kicad_pro";
  for (const char* project : {"{}", R"({"board":{"design_settings":{"rules":{"min_clearance":0.1}}}})"}) {
    std::ofstream(pro) << project;
    check_legacy(io::read_design_rules(f.pcb.string()));
  }
  std::ofstream(pro) << R"({"board":{"design_settings":{"rules":{"min_track_width":0.2,"allow_blind_buried_vias":false,"allow_microvias":false,"use_height_for_length_calcs":false},"rule_severities":{"track_width":"ignore"}}}})";
  const auto ignored = io::read_design_rules(f.pcb.string());
  check_legacy(ignored);
  CHECK(ignored.minimums.clearance == 90'000);
  CHECK(ignored.use_height_for_length);
  CHECK_FALSE(ignored.severities.contains("track_width"));
  std::ofstream(pro) << R"({"board":{"design_settings":{"rules":{"min_track_width":0,"min_via_diameter":0}}}})";
  check_legacy(io::read_design_rules(f.pcb.string()));
}

TEST_CASE("legacy classes win project definitions without suppressing project board settings", "[rules][io]") {
  const Files f("legacy_classes", board_text(
      "(net_class \"Default\" \"\" (clearance 0.1) (trace_width 0.31))\n"
      "(net_class \"Signal\" \"\" (trace_width 0.45) (add_net \"SIG\"))\n"
      "(net_class \"LegacyOnly\" \"\" (add_net \"GND\"))\n"
      "(segment (start 4 3) (end 16 3) (width 0.2) (layer \"F.Cu\") (net 1))\n"), "");
  const auto lb = io::read_board_file(f.pcb.string());
  auto rules = io::read_design_rules(f.pcb.string());
  CHECK(rules.class_for("SIG").track_width == 450'000);
  CHECK(rules.class_for("GND").track_width == 200'000);
  std::ofstream(f.dir / "b.kicad_pro") << R"({"board":{"design_settings":{"rules":{"min_track_width":0.24}}},"net_settings":{"classes":[{"name":"Default","track_width":0.27},{"name":"Signal","track_width":null}],"netclass_patterns":[{"pattern":"*","netclass":"Signal"}],"netclass_assignments":{"GND":"Signal"}}})";
  rules = io::read_design_rules(f.pcb.string());
  REQUIRE(rules.classes.size() == 3);
  CHECK(rules.default_class().track_width == 310'000);
  CHECK(rules.class_for("SIG").track_width == 450'000);
  CHECK(rules.class_for("SIG").clearance == 200'000);
  CHECK(rules.class_for("GND").name == "LegacyOnly");
  CHECK(rules.class_for("unassigned").name == "Default");
  CHECK(rules.minimums.track_width == 240'000);
  CHECK(drc::run_drc(lb.board, rules).counts().at("track_width") == 1);
}

TEST_CASE("nonlegacy project classes inherit Default dimensions and preserve explicit zero", "[rules][io]") {
  const Files f("project_classes", board_text(""), "");
  std::ofstream(f.dir / "b.kicad_pro") << R"({"net_settings":{"classes":[{"name":"Default","track_width":0.27},{"name":"Signal","track_width":null}],"netclass_assignments":{"SIG":"Signal"}}})";
  auto rules = io::read_design_rules(f.pcb.string());
  REQUIRE(rules.classes.size() == 2);
  CHECK(rules.class_for("SIG").name == "Signal");
  CHECK(rules.class_for("SIG").track_width == 270'000);
  CHECK(rules.class_for("SIG").clearance == 200'000);
  std::ofstream(f.dir / "b.kicad_pro") << R"({"net_settings":{"classes":[{"name":"Signal","track_width":0}],"netclass_assignments":{"SIG":"Signal"}}})";
  rules = io::read_design_rules(f.pcb.string());
  CHECK(rules.default_class().track_width == 200'000);
  CHECK(rules.class_for("SIG").track_width == 0);
}

TEST_CASE("legacy migration is triggered by rule tokens, not the setup container or local mask fields", "[rules][io]") {
  const std::string track = "(segment (start 4 3) (end 16 3) (width 0.25) (layer \"F.Cu\") (net 1))\n";
  for (const auto& [setup, suppress] : std::initializer_list<std::pair<const char*, bool>>{
           {"(setup (via_min_size 0.45))", true},
           {"(setup (user_trace_width 0.4))", true},
           {"(setup (defaults (edge_clearance 0.3)))", true},
           {"(setup)", false},
           {"(setup (pad_to_mask_clearance 0.1))", false},
           {"(setup (solder_mask_min_width 0.07))", false},
           {"(setup (last_trace_width 0.4))", false}}) {
    INFO(setup);
    const Files f("migration_trigger", board_text(std::string(setup) + track), "");
    std::ofstream(f.dir / "b.kicad_pro") << R"({"board":{"design_settings":{"rules":{"min_track_width":0.3}}},"net_settings":{"classes":[{"name":"Default","track_width":0.27}]}})";
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    CHECK(rules.minimums.track_width == (suppress ? 200'000 : 300'000));
    CHECK(rules.default_class().track_width == 270'000);  // Design-settings migration does not suppress project classes.
    CHECK(drc::run_drc(lb.board, rules).counts().contains("track_width") == !suppress);
  }
}

TEST_CASE("disallow track on inner layers: other nets avoid them, GND may still use them", "[rules][route]") {
  const Files free_board("free", board_text(kOuterWall), "");
  const auto before = route_board(free_board);
  CHECK(before.routed == 2);  // both nets cross the wall on an inner layer
  CHECK(has_track(before, 1, true));

  const Files ruled("ruled", board_text(kOuterWall), kInnerGndOnly);
  const auto after = route_board(ruled);
  CHECK(after.routed == 1);             // SIG cannot cross the wall
  CHECK_FALSE(has_track(after, 1, true));
  CHECK(has_track(after, 2, true));      // GND still uses an inner layer
}

TEST_CASE("physical_hole_clearance keeps vias out of same-net SMD pads, except where the condition excludes them",
          "[rules][route]") {
  const std::string rule =
      "(rule \"no via in pad\" (constraint physical_hole_clearance (min 0.05mm))\n"
      "  (condition \"A.Type == 'Via' && B.Type == 'Pad' && B.Pad_Type == 'SMD' && B.Reference != 'R2'\"))\n";
  const Files f("vip", board_text(""), rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto with_rule = io::read_design_rules(f.pcb.string());
  const model::DesignRules no_rule = [&] {
    auto r = with_rule;
    r.custom.clear();
    return r;
  }();
  const geom::Point r1_sig{4'000'000, 3'000'000}, r2_sig{16'000'000, 3'000'000};
  const Coord d = 600'000, drill = 300'000;
  {
    route::Obstacles obs(lb.board, no_rule);
    CHECK(obs.via_state(r1_sig, d, drill, 1, 0, false) == 0);  // KiCad's default rules allow a via in its own pad
  }
  route::Obstacles obs(lb.board, with_rule);
  CHECK(obs.via_state(r1_sig, d, drill, 1, 0, false) == 2);
  CHECK(obs.fixed_via_code(r1_sig, d, drill, 0, 1) == route::Obstacles::kBlocked);  // cached path agrees
  CHECK(obs.via_state(r2_sig, d, drill, 1, 0, false) == 0);                      // R2 is excluded
  CHECK(obs.via_state({4'000'000, 4'300'000}, d, drill, 1, 0, false) == 0);        // beside the pad
  CHECK_FALSE(obs.needs_exact_routing());  // net-independent rule: cache remains valid
}

// A plated hole without a net at (10, 3), on the straight line between the two SIG pads: drill 0.8, pad 1.2 mm.
const char* kHoleInTheWay =
    "  (footprint \"H\" (layer \"F.Cu\") (at 10 3)\n"
    "    (property \"Reference\" \"H1\" (at 0 0) (layer \"F.SilkS\"))\n"
    "    (pad \"1\" thru_hole circle (at 0 0) (size 1.2 1.2) (drill 0.8) (layers \"*.Cu\"))\n  )\n";
const char* kHoleKeepaway = "(version 1)\n(rule \"hole keepaway\" (constraint physical_hole_clearance (min 1mm)))\n";

TEST_CASE("physical_hole_clearance: new tracks keep the rule's distance from holes", "[rules][route]") {
  const Files plain("phc_track_plain", board_text(kHoleInTheWay), "");
  const Files ruled("phc_track_ruled", board_text(kHoleInTheWay), kHoleKeepaway);
  const geom::Shape hole = geom::Shape::point({10'000'000, 3'000'000}, 400'000);
  // A 0.25 mm track 1.2 mm from the hole's centre: 0.475 mm from the pad (legal by clearance), 0.675 mm from the hole.
  const geom::Point a{8'000'000, 4'200'000}, b{12'000'000, 4'200'000};
  {
    auto lb = io::read_board_file(plain.pcb.string());
    const auto rules = io::read_design_rules(plain.pcb.string());
    route::Obstacles obs(lb.board, rules);
    CHECK(obs.segment_state(a, b, 0, 250'000, 1, false) == 0);
    CHECK(obs.fixed_code({10'000'000, 4'200'000}, 0, 125'000, 0, 1) != route::Obstacles::kBlocked);
  }
  {
    auto lb = io::read_board_file(ruled.pcb.string());
    const auto rules = io::read_design_rules(ruled.pcb.string());
    route::Obstacles obs(lb.board, rules);
    for (int l = 0; l < 4; ++l) CHECK(obs.segment_state(a, b, l, 250'000, 1, false) == 2);  // the hole is on every layer
    CHECK(obs.fixed_code({10'000'000, 4'200'000}, 0, 125'000, 0, 1) == route::Obstacles::kBlocked);  // cached path agrees
    CHECK(obs.segment_state({8'000'000, 5'000'000}, {12'000'000, 5'000'000}, 0, 250'000, 1, false) == 0);  // 1.475 mm away
    CHECK_FALSE(obs.needs_exact_routing());
  }
  // Routed: without the rule the SIG track passes the hole closer than 1 mm; with it no track does.
  auto near_hole = [&](const route::RouteResult& r) {
    int n = 0;
    for (const auto& t : r.tracks) n += geom::closer_than(geom::Shape::segment(t.a, t.b, t.width / 2), hole, 1'000'000);
    return n;
  };
  const auto before = route_board(plain);
  REQUIRE(before.routed == 2);
  CHECK(near_hole(before) > 0);
  const auto after = route_board(ruled);
  CHECK(after.routed == 2);
  CHECK(near_hole(after) == 0);
}

TEST_CASE("physical_hole_clearance: via holes and routed copper of any net keep the rule's distance", "[rules][route]") {
  const Files f("phc_routed", board_text(""), kHoleKeepaway);
  auto lb = io::read_board_file(f.pcb.string());
  const auto with_rule = io::read_design_rules(f.pcb.string());
  const model::DesignRules no_rule = [&] {
    auto r = with_rule;
    r.custom.clear();
    return r;
  }();
  route::Obstacles ruled(lb.board, with_rule), plain(lb.board, no_rule);
  // Routed copper is registered after the models are built: a GND track on In1 (connection 7) and a GND via (connection 8).
  model::Track t;
  t.a = {6'000'000, 5'000'000};
  t.b = {14'000'000, 5'000'000};
  t.width = 250'000;
  t.layer = 1;
  t.net = 2;
  lb.board.tracks.push_back(t);
  model::Via v;
  v.pos = {10'000'000, 8'000'000};
  v.size = 600'000;
  v.drill = 300'000;
  v.layer_top = 0;
  v.layer_bottom = 3;
  v.net = 2;
  lb.board.vias.push_back(v);
  for (route::Obstacles* o : {&ruled, &plain}) {
    o->add_track(static_cast<int>(lb.board.tracks.size()) - 1, 7);
    o->add_via(static_cast<int>(lb.board.vias.size()) - 1, 8);
  }
  // A new via 0.9 mm beside the routed track: copper 0.475 mm apart, hole 0.625 mm from the track.
  const geom::Point vp{10'000'000, 5'900'000};
  for (model::NetId net : {1, 2}) {  // another net, and the track's own net
    CHECK(plain.via_state(vp, 600'000, 300'000, net, 0, false) == 0);
    CHECK(ruled.via_state(vp, 600'000, 300'000, net, 0, false) == 2);
    std::vector<int> owners;
    CHECK(ruled.via_state(vp, 600'000, 300'000, net, 0, true, &owners) == 1);  // rippable, not fixed
    CHECK(std::find(owners.begin(), owners.end(), 7) != owners.end());
    // The search's routed-copper check agrees with the exact one.
    CHECK(ruled.routed_state(geom::Shape::point(vp, 300'000), 1, net, drc::ItemKind::Via, false, nullptr, true, 150'000) == 2);
    CHECK(ruled.routed_via_state(geom::Shape::point(vp, 300'000), model::layer_bit(1), net, false, 150'000) == 2);
  }
  // A new track 0.9 mm beside the routed via: copper 0.475 mm apart, 0.625 mm from its hole.
  const geom::Point a{8'000'000, 8'900'000}, b{12'000'000, 8'900'000};
  for (model::NetId net : {1, 2}) {
    CHECK(plain.segment_state(a, b, 3, 250'000, net, false) == 0);
    CHECK(ruled.segment_state(a, b, 3, 250'000, net, false) == 2);
    std::vector<int> owners;
    CHECK(ruled.segment_state(a, b, 3, 250'000, net, true, &owners) == 1);
    CHECK(std::find(owners.begin(), owners.end(), 8) != owners.end());
    CHECK(ruled.routed_state(geom::Shape::segment(a, b, 125'000), 3, net, drc::ItemKind::Track, false, nullptr) == 2);
  }
}

// The JLCPCB rule set's "Hole to copper": a custom hole_clearance rule above the board minimum (0.254 mm against 0.2 on a
// 1,194-connection WholeBoard board, where 0.5 mm vias with 0.15 mm clearance came 0.2395 mm from other nets' copper).
TEST_CASE("custom hole_clearance rules: the router keeps them between holes and other nets' copper", "[rules][route]") {
  const Files plain("hc_track_plain", board_text(kHoleInTheWay), "");
  const Files ruled("hc_track_ruled", board_text(kHoleInTheWay), "(version 1)\n(rule \"hole to copper\" (constraint hole_clearance (min 1mm)))\n");
  const geom::Shape hole = geom::Shape::point({10'000'000, 3'000'000}, 400'000);
  // A 0.25 mm track 1.2 mm from the hole's centre: legal by clearance, 0.675 mm from the hole.
  const geom::Point a{8'000'000, 4'200'000}, b{12'000'000, 4'200'000};
  {
    auto lb = io::read_board_file(plain.pcb.string());
    const auto rules = io::read_design_rules(plain.pcb.string());
    route::Obstacles obs(lb.board, rules);
    CHECK(obs.segment_state(a, b, 0, 250'000, 1, false) == 0);
    CHECK(obs.rules().router_hole_clearance() == rules.minimums.hole_clearance);
  }
  auto lb = io::read_board_file(ruled.pcb.string());
  const auto rules = io::read_design_rules(ruled.pcb.string());
  route::Obstacles obs(lb.board, rules);
  CHECK(obs.rules().router_hole_clearance() == 1'000'000);
  CHECK(obs.rules().warnings().empty());  // no condition, no layer: exact, nothing to warn about
  for (int l = 0; l < 4; ++l) CHECK(obs.segment_state(a, b, l, 250'000, 1, false) == 2);
  CHECK(obs.fixed_code({10'000'000, 4'200'000}, 0, 125'000, 0, 1) == route::Obstacles::kBlocked);  // cached path agrees
  CHECK(obs.segment_state({8'000'000, 5'000'000}, {12'000'000, 5'000'000}, 0, 250'000, 1, false) == 0);  // 1.475 mm away
  // A new via of another net 1.5 mm from the pad's centre: copper 0.6 mm apart (legal by clearance), its hole 0.75 mm from the pad.
  CHECK(obs.via_state({10'000'000, 4'500'000}, 600'000, 300'000, 1, 0, false) == 2);
  // Routed: the tracks keep the rule's distance, and the DRC finds no hole_clearance violation.
  const auto after = route_board(ruled);
  CHECK(after.routed == 2);
  for (const auto& t : after.tracks) CHECK_FALSE(geom::closer_than(geom::Shape::segment(t.a, t.b, t.width / 2), hole, 1'000'000));
  lb.board.tracks.insert(lb.board.tracks.end(), after.tracks.begin(), after.tracks.end());
  lb.board.vias.insert(lb.board.vias.end(), after.vias.begin(), after.vias.end());
  CHECK_FALSE(drc::run_drc(lb.board, rules).counts().contains("hole_clearance"));
  // A rule with a condition is kept everywhere by the router, and says so.
  const Files cond("hc_cond", board_text(kHoleInTheWay),
                   "(version 1)\n(rule \"hv holes\" (condition \"A.NetName == 'SIG'\") (constraint hole_clearance (min 0.8mm)))\n");
  auto lc = io::read_board_file(cond.pcb.string());
  const auto rc = io::read_design_rules(cond.pcb.string());
  const drc::RuleEngine re(lc.board, rc);
  CHECK(re.router_hole_clearance() == 800'000);
  REQUIRE(re.warnings().size() == 1);
  CHECK(re.warnings().front().find("rule 'hv holes'") != std::string::npos);
}

TEST_CASE("physical_hole_clearance between a net's vias and its own tracks leaves the net without vias", "[rules][route]") {
  // Both nets need a via to cross the wall, and the tracks that end in a via touch its hole: KiCad reports each
  // such pair, so no via may be placed.
  const Files free_board("phc_own_free", board_text(kOuterWall), "");
  const auto before = route_board(free_board);
  REQUIRE(before.routed == 2);
  REQUIRE_FALSE(before.vias.empty());
  const Files f("phc_own", board_text(kOuterWall), kHoleKeepaway);
  const auto r = route_board(f);
  CHECK(r.vias.empty());
  CHECK(r.routed == 0);
  // A rule limited to vias against pads leaves vias usable.
  const Files pads_only("phc_own_pads", board_text(kOuterWall),
                        "(version 1)\n(rule \"no via in pad\" (constraint physical_hole_clearance (min 0.05mm))\n"
                        "  (condition \"A.Type == 'Via' && B.Type == 'Pad'\"))\n");
  CHECK(route_board(pads_only).routed == 2);
}

// Issue #64: physical_clearance holds whatever the nets, so "A.Type == 'Via' && B.Type == 'Pad'" keeps vias out of and away from
// the pads of their own net, which the net-class clearance does not.
const char* kViaNotInPad =
    "(version 1)\n(rule \"via_not_in_pad\" (constraint physical_clearance (min 0.1mm)) (condition \"A.Type == 'Via' && B.Type == 'Pad'\"))\n";

TEST_CASE("physical_clearance keeps vias out of and away from pads of their own net", "[rules][route]") {
  const Files f("pc_vip", board_text(""), kViaNotInPad);
  auto lb = io::read_board_file(f.pcb.string());
  const auto with_rule = io::read_design_rules(f.pcb.string());
  const model::DesignRules no_rule = [&] {
    auto r = with_rule;
    r.custom.clear();
    return r;
  }();
  // R1's SIG pad spans (3.5..4.5, 2.5..3.5) mm. A 0.6 mm via at its centre, 0.05 mm below it, and 0.2 mm below it.
  const geom::Point in_pad{4'000'000, 3'000'000}, below{4'000'000, 3'850'000}, clear{4'000'000, 4'000'000};
  const Coord d = 600'000, drill = 300'000;
  {
    route::Obstacles obs(lb.board, no_rule);
    CHECK(obs.via_state(in_pad, d, drill, 1, 0, false) == 0);  // the net-class clearance does not hold within a net
    CHECK(obs.via_state(below, d, drill, 1, 0, false) == 0);
  }
  route::Obstacles obs(lb.board, with_rule);
  CHECK(obs.via_state(in_pad, d, drill, 1, 0, false) == 2);
  CHECK(obs.via_state(below, d, drill, 1, 0, false) == 2);
  CHECK(obs.via_state(clear, d, drill, 1, 0, false) == 0);
  CHECK(obs.fixed_via_code(in_pad, d, drill, 0, 1) == route::Obstacles::kBlocked);  // the cached paths agree
  CHECK(obs.fixed_via_code(below, d, drill, 0, 1) == route::Obstacles::kBlocked);
  CHECK(obs.fixed_via_code_reference(below, d, drill, 0, 1) == route::Obstacles::kBlocked);
  CHECK(obs.fixed_via_code(clear, d, drill, 0, 1) != route::Obstacles::kBlocked);
  CHECK(obs.segment_state(in_pad, {8'000'000, 3'000'000}, 0, 250'000, 1, false) == 0);  // tracks: the rule is about vias
  CHECK_FALSE(obs.needs_exact_routing());  // the condition does not tell nets apart: the cache stays
  CHECK(obs.rules().warnings().empty());
  CHECK_FALSE(obs.rules().via_rule_hits_own_tracks(1));
  // The DRC reports a via in its own pad as KiCad does: a clearance violation named after the rule.
  auto lv = io::read_board_file(f.pcb.string());
  lv.board.vias.push_back({});
  auto& v = lv.board.vias.back();
  v.pos = in_pad, v.size = d, v.drill = drill, v.layer_top = 0, v.layer_bottom = 3, v.net = 1;
  const auto rep = drc::run_drc(lv.board, with_rule);
  int named = 0;
  for (const auto& x : rep.violations) named += x.type == "clearance" && x.description.find("via_not_in_pad") != std::string::npos;
  CHECK(named == 1);
  CHECK_FALSE(drc::run_drc(lv.board, no_rule).counts().contains("clearance"));
  // A later rule with severity ignore turns it off, as in KiCad.
  auto ignored = with_rule;
  ignored.custom.push_back(ignored.custom.front());
  ignored.custom.back().name = "allowed";
  ignored.custom.back().severity = "ignore";
  CHECK_FALSE(drc::run_drc(lv.board, ignored).counts().contains("clearance"));
  CHECK(route::Obstacles(lb.board, ignored).via_state(in_pad, d, drill, 1, 0, false) == 0);
  // Routed under the rule, with the wall forcing vias: both nets connect, and the DRC finds no via near a pad.
  const Files walled("pc_vip_wall", board_text(kOuterWall), kViaNotInPad);
  const auto r = route_board(walled);
  CHECK(r.routed == 2);
  CHECK_FALSE(r.vias.empty());
  auto lw = io::read_board_file(walled.pcb.string());
  const auto rw = io::read_design_rules(walled.pcb.string());
  lw.board.tracks.insert(lw.board.tracks.end(), r.tracks.begin(), r.tracks.end());
  lw.board.vias.insert(lw.board.vias.end(), r.vias.begin(), r.vias.end());
  CHECK_FALSE(drc::run_drc(lw.board, rw).counts().contains("clearance"));
}

TEST_CASE("physical_clearance between tracks and pads: kept against other nets, left out where a track meets its own pad",
          "[rules][route]") {
  const Files f("pc_track", board_text(""),
                "(version 1)\n(rule \"pad keepaway\" (constraint physical_clearance (min 1mm)) (condition \"A.Type == 'Track' && B.Type == 'Pad'\"))\n");
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  // Every connection touches its pads, so the rule cannot hold there: the router leaves those pairs out and says so.
  REQUIRE(obs.rules().warnings().size() == 1);
  CHECK(obs.rules().warnings().front().find("rule 'pad keepaway'") != std::string::npos);
  CHECK(obs.segment_state({4'000'000, 3'000'000}, {8'000'000, 3'000'000}, 0, 250'000, 1, false) == 0);  // SIG leaves its own pad
  // A GND track 0.5 mm above R1's SIG pad: legal by clearance, inside the rule's 1 mm.
  const geom::Point a{2'000'000, 1'875'000}, b{6'000'000, 1'875'000};
  CHECK(obs.segment_state(a, b, 0, 250'000, 2, false) == 2);
  CHECK(obs.segment_state(a, b, 1, 250'000, 2, false) == 0);  // the pad is on F.Cu only
  // The cache: legal there only for SIG, whose tracks may touch the pad.
  CHECK(obs.fixed_code({4'000'000, 1'875'000}, 0, 125'000, 0, 2) == 1);
  // A rule between a net's vias and its own tracks leaves the net without vias, as physical_hole_clearance does.
  const Files g("pc_via_track", board_text(""),
                "(version 1)\n(rule \"via keepaway\" (constraint physical_clearance (min 0.1mm)) (condition \"A.Type == 'Via' && B.Type == 'Track'\"))\n");
  auto lg = io::read_board_file(g.pcb.string());
  const auto rg = io::read_design_rules(g.pcb.string());  // the engine keeps a reference
  const drc::RuleEngine re(lg.board, rg);
  CHECK(re.via_rule_hits_own_tracks(1));
}

TEST_CASE("a keepout that forbids only vias blocks vias and lets tracks through", "[rules][route]") {
  const std::string ko =
      "  (zone (net 0) (net_name \"\") (layers \"B.Cu\") (name \"tc\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks allowed) (vias not_allowed) (pads allowed) (copperpour not_allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 8 4) (xy 12 4) (xy 12 6) (xy 8 6))))\n";
  const Files f("viako", board_text(ko), "");
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  const geom::Point inside{10'000'000, 5'000'000};
  CHECK(obs.via_state(inside, 600'000, 300'000, 1, 0, false) == 2);
  CHECK(obs.fixed_via_code(inside, 600'000, 300'000, 0, 1) == route::Obstacles::kBlocked);
  CHECK(obs.segment_state({8'500'000, 5'000'000}, {11'500'000, 5'000'000}, 3, 250'000, 1, false) == 0);
}

namespace {
// Routed copper the DRC reports as items_not_allowed under the rules of `f` (the router's result added to the board).
int disallowed_routed(const Files& f, const route::RouteResult& r) {
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const auto fixed = lb.board.tracks.size() + lb.board.vias.size();
  lb.board.tracks.insert(lb.board.tracks.end(), r.tracks.begin(), r.tracks.end());
  lb.board.vias.insert(lb.board.vias.end(), r.vias.begin(), r.vias.end());
  const drc::RuleEngine re(lb.board, rules);
  int n = 0;
  for (const auto& it : drc::build_copper(lb.board).items) {
    if (it.kind != drc::ItemKind::Track && it.kind != drc::ItemKind::Via) continue;
    bool hit = false;
    for (int l = 0; l < lb.board.copper_count(); ++l)
      if (it.layers & model::layer_bit(l)) hit = hit || re.disallowed(it, l).has_value();
    n += hit;
  }
  return fixed == 0 ? n : -1;  // these boards start without copper
}

// Routes `f` with its custom rules removed: what the rules have to change.
route::RouteResult route_without_rules(const Files& f) {
  const auto lb = io::read_board_file(f.pcb.string());
  auto rules = io::read_design_rules(f.pcb.string());
  rules.custom.clear();
  route::RouterOptions o;
  o.work_budget = 2'000'000;
  o.gpu_device = -1;
  o.time_limit_s = 600;
  return route::Router(lb.board, rules, o).run();
}
}  // namespace

TEST_CASE("positional disallow: the router keeps a named net out of an area and lets other nets through", "[rules][route]") {
  // A rule area without keepout flags across the middle of F.Cu; the rule closes it to SIG only, so the cached
  // per-class obstacle codes (SIG and GND share a class) cannot represent it.
  const std::string area =
      "  (zone (net 0) (net_name \"\") (layers \"F.Cu\") (name \"noroute\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 9 0) (xy 11 0) (xy 11 10) (xy 9 10))))\n";
  const std::string rule =
      "(version 1)\n(rule \"SIG off noroute\" (condition \"A.intersectsArea('noroute') && A.NetName == 'SIG'\") (constraint disallow track via))\n";
  const Files f("area_net", board_text(area), rule);
  CHECK(disallowed_routed(f, route_without_rules(f)) > 0);  // SIG's straight F.Cu route crosses the area
  const auto r = route_board(f);
  CHECK(r.routed == 2);
  CHECK(disallowed_routed(f, r) == 0);
  bool gnd_crosses = false;  // on F.Cu, through the area
  for (const auto& t : r.tracks) gnd_crosses = gnd_crosses || (t.net == 2 && t.layer == 0 && std::min(t.a.x, t.b.x) < 10'000'000 && std::max(t.a.x, t.b.x) > 10'000'000);
  CHECK(gnd_crosses);
}

TEST_CASE("positional disallow: no vias in a footprint courtyard", "[rules][route]") {
  // The outer-layer wall forces both nets onto an inner layer; U1's courtyard (x 7..13) covers the wall's
  // surroundings, so the vias must sit beside the pads instead.
  const std::string u1 =
      "  (footprint \"U\" (layer \"F.Cu\") (at 10 5)\n"
      "    (property \"Reference\" \"U1\" (at 0 0) (layer \"F.SilkS\"))\n"
      "    (fp_rect (start -3 -4.5) (end 3 4.5) (layer \"F.CrtYd\") (stroke (width 0.05) (type solid)))\n  )\n";
  const std::string rule = "(version 1)\n(rule \"no vias under U1\" (condition \"A.intersectsCourtyard('U1')\") (constraint disallow via))\n";
  const Files f("court_vias", board_text(std::string(kOuterWall) + u1), rule);
  CHECK(disallowed_routed(f, route_without_rules(f)) > 0);
  const auto r = route_board(f);
  CHECK(r.routed == 2);
  CHECK_FALSE(r.vias.empty());
  CHECK(disallowed_routed(f, r) == 0);
}

TEST_CASE("positional disallow through_via: a blind via over the whole stack is a through via", "[rules][route]") {
  // Where a through via is blocked the router tries a blind via over the layers the path joins. From F.Cu to
  // B.Cu that span is the whole stack and the via is written as a through via, so the rule must judge it as one.
  const std::string u1 =
      "  (footprint \"U\" (layer \"F.Cu\") (at 10 5)\n"
      "    (property \"Reference\" \"U1\" (at 0 0) (layer \"F.SilkS\"))\n"
      "    (fp_rect (start -3 -4.5) (end 3 4.5) (layer \"F.CrtYd\") (stroke (width 0.05) (type solid)))\n  )\n";
  const std::string rule =
      "(version 1)\n(rule \"no through vias under U1\" (condition \"A.intersectsCourtyard('U1')\") (constraint disallow through_via))\n";
  const Files f("through_span", board_text(u1), rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const route::Obstacles obs(lb.board, rules);
  const geom::Point under{10'000'000, 5'000'000}, beside{14'000'000, 5'000'000};
  const Coord d = 600'000, drill = 300'000;
  CHECK(obs.via_state(under, d, drill, 1, 0, false) == 2);
  CHECK(obs.via_state_span(under, d, drill, 1, 0, false, nullptr, 0, 3) == 2);  // F.Cu to B.Cu: a through via
  CHECK(obs.via_state_span(under, d, drill, 1, 0, false, nullptr, 0, 1) == 0);  // a real blind via is not named
  CHECK(obs.via_state_span(under, d, drill, 1, 0, false, nullptr, 1, 2) == 0);  // nor a buried one
  CHECK(obs.via_state_span(beside, d, drill, 1, 0, false, nullptr, 0, 3) == 0);

  // Routed: tracks may cross the middle on B.Cu only, and the courtyard covers every place a via could go.
  const std::string wall =
      "  (zone (net 0) (net_name \"\") (layers \"F.Cu\" \"In1.Cu\" \"In2.Cu\") (name \"wall\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks not_allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 9 0) (xy 11 0) (xy 11 10) (xy 9 10))))\n";
  const std::string all =
      "  (footprint \"U\" (layer \"F.Cu\") (at 10 5)\n"
      "    (property \"Reference\" \"U1\" (at 0 0) (layer \"F.SilkS\"))\n"
      "    (fp_rect (start -10 -5) (end 10 5) (layer \"F.CrtYd\") (stroke (width 0.05) (type solid)))\n  )\n";
  const Files g("through_span_routed", board_text(wall + all), rule);
  const auto gb = io::read_board_file(g.pcb.string());
  auto grules = io::read_design_rules(g.pcb.string());
  grules.minimums.allow_blind_buried_vias = true;
  route::RouterOptions o;
  o.work_budget = 2'000'000;
  o.gpu_device = -1;
  o.time_limit_s = 600;
  o.blind_vias = true;
  const auto r = route::Router(gb.board, grules, o).run();
  CHECK(r.routed == 2);  // on blind vias from F.Cu and buried or blind ones down to B.Cu
  for (const auto& v : r.vias) CHECK_FALSE((v.layer_top == 0 && v.layer_bottom == 3));
  CHECK(disallowed_routed(g, r) == 0);
}

TEST_CASE("disallow via also forbids blind and buried vias", "[rules][route]") {
  const std::string rule = "(version 1)\n(rule \"no SIG vias\" (condition \"A.NetName == 'SIG'\") (constraint disallow via))\n";
  const Files f("noblind", board_text(kOuterWall), rule);
  const auto lb = io::read_board_file(f.pcb.string());
  auto rules = io::read_design_rules(f.pcb.string());
  rules.minimums.allow_blind_buried_vias = true;
  route::RouterOptions o;
  o.work_budget = 2'000'000;
  o.gpu_device = -1;
  o.time_limit_s = 600;
  o.blind_vias = true;
  const auto r = route::Router(lb.board, rules, o).run();
  for (const auto& v : r.vias) CHECK(v.net != 1);
  CHECK(r.routed == 1);  // SIG needs a via to cross the wall; GND does not care
}

TEST_CASE("disallow blind_via or buried_via or micro_via alone stops the router placing that via type", "[rules][route]") {
  // Vias are forbidden on B.Cu everywhere, so no through via fits; the wall is crossed on In1 through a via from
  // F.Cu to In1: a micro via or a blind via, whichever the options allow.
  const std::string no_bottom_vias =
      "  (zone (net 0) (net_name \"\") (layers \"B.Cu\") (name \"nobv\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks allowed) (vias not_allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 0 0) (xy 20 0) (xy 20 10) (xy 0 10))))\n";
  const std::string board = board_text(std::string(kOuterWall) + no_bottom_vias);
  auto run = [&](const std::string& name, const std::string& word, bool blind, bool micro) {
    const Files f(name, board, word.empty() ? std::string() : "(version 1)\n(rule \"SIG\" (condition \"A.NetName == 'SIG'\") (constraint disallow " + word + "))\n");
    const auto lb = io::read_board_file(f.pcb.string());
    auto rules = io::read_design_rules(f.pcb.string());
    rules.minimums.allow_blind_buried_vias = true;
    rules.minimums.allow_microvias = true;
    route::RouterOptions o;
    o.work_budget = 2'000'000;
    o.gpu_device = -1;
    o.time_limit_s = 600;
    o.blind_vias = blind;
    o.micro_vias = micro;
    return route::Router(lb.board, rules, o).run();
  };
  auto sig_vias = [](const route::RouteResult& r, model::ViaType type) {
    int n = 0;
    for (const auto& v : r.vias) n += v.net == 1 && v.type == type;
    return n;
  };
  {
    const auto r = run("bv_free", "", true, false);
    REQUIRE(r.routed == 2);
    CHECK(sig_vias(r, model::ViaType::Blind) > 0);
  }
  for (const char* word : {"blind_via", "buried_via"}) {  // one via type in the board model: either word forbids both
    const auto r = run(std::string("bv_") + word, word, true, false);
    CHECK(r.routed == 1);  // GND still crosses
    for (const auto& v : r.vias) CHECK(v.net != 1);
  }
  {
    const auto r = run("mv_free", "", false, true);
    REQUIRE(r.routed == 2);
    CHECK(sig_vias(r, model::ViaType::Micro) > 0);
  }
  {
    const auto r = run("mv_rule", "micro_via", false, true);
    CHECK(r.routed == 1);
    for (const auto& v : r.vias) CHECK(v.net != 1);
  }
  {
    // With both types available, SIG falls back to the type the rule leaves it.
    const auto r = run("mv_rule_blind", "micro_via", true, true);
    CHECK(r.routed == 2);
    CHECK(sig_vias(r, model::ViaType::Micro) == 0);
    CHECK(sig_vias(r, model::ViaType::Blind) > 0);
    const auto q = run("bv_rule_micro", "blind_via", true, true);
    CHECK(q.routed == 2);
    CHECK(sig_vias(q, model::ViaType::Blind) == 0);
    CHECK(sig_vias(q, model::ViaType::Micro) > 0);
  }
}

TEST_CASE("lazy codes: unknown until written, allocated by chunk", "[route]") {
  route::LazyCodes c;
  CHECK(c.empty());
  c.init(10'000);
  CHECK(c.bytes() == 0);
  CHECK(c.get(9'999) == route::LazyCodes::kUnknown);
  CHECK(c[5] == route::LazyCodes::kUnknown);  // reading through [] allocates the chunk, all unknown
  c[5] = 7;
  c[9'999] = -3;
  CHECK(c.get(5) == 7);
  CHECK(c.get(6) == route::LazyCodes::kUnknown);
  CHECK(c.get(9'999) == -3);
  CHECK(c.bytes() == 2 * route::LazyCodes::kChunk * sizeof(std::int32_t));
  c.init(10);
  CHECK(c.get(5) == route::LazyCodes::kUnknown);
  std::size_t held = 0;  // a counter shared by several, kept equal to the bytes they hold
  route::LazyCodes d, e;
  d.init(10'000, &held);
  e.init(10'000, &held);
  d[1] = 1;
  d[9'000] = 2;
  e[3] = 3;
  CHECK(held == 3 * route::LazyCodes::kChunk * sizeof(std::int32_t));
  d.release();
  CHECK(held == route::LazyCodes::kChunk * sizeof(std::int32_t));
  CHECK(d.get(1) == route::LazyCodes::kUnknown);
  CHECK(e.get(3) == 3);
  // for_each_known matches per-index get() across chunk boundaries and unallocated chunks.
  route::LazyCodes f;
  f.init(20'000);
  f[10] = 11;
  f[4095] = 22;
  f[4096] = 33;
  f[12'500] = -4;
  for (std::pair<std::size_t, std::size_t> span : {std::pair<std::size_t, std::size_t>{0, 20'000}, {4090, 20}, {4096, 8000}, {8000, 5000}}) {
    std::vector<std::pair<std::size_t, std::int32_t>> got, ref;
    f.for_each_known(span.first, span.second, [&](std::size_t off, std::int32_t v) { got.emplace_back(off, v); });
    for (std::size_t k = 0; k < span.second; ++k) {
      const std::int32_t v = f.get(span.first + k);
      if (v != route::LazyCodes::kUnknown) ref.emplace_back(k, v);
    }
    REQUIRE(got == ref);
  }
}

bool same_copper(const route::RouteResult& x, const route::RouteResult& y) {
  if (x.routed != y.routed || x.tracks.size() != y.tracks.size() || x.vias.size() != y.vias.size()) return false;
  for (std::size_t i = 0; i < x.tracks.size(); ++i) {
    const auto &s = x.tracks[i], &t = y.tracks[i];
    if (!(s.a == t.a && s.b == t.b && s.width == t.width && s.layer == t.layer && s.net == t.net)) return false;
  }
  for (std::size_t i = 0; i < x.vias.size(); ++i) {
    const auto &u = x.vias[i], &v = y.vias[i];
    if (!(u.pos == v.pos && u.size == v.size && u.drill == v.drill && u.net == v.net)) return false;
  }
  return true;
}

TEST_CASE("obstacle caches: classes with the same values share one, and the memory bound is deterministic", "[route]") {
  // Issue #54: one cache per class (and track width) per router, so a board with a class per impedance pair ran out of memory.
  auto run = [](const Files& f, bool split, Coord other_clearance, double mb) {
    const auto lb = io::read_board_file(f.pcb.string());
    auto rules = io::read_design_rules(f.pcb.string());
    if (split) {  // SIG in a class of its own
      model::NetClass other = rules.default_class();
      other.name = "Other";
      if (other_clearance > 0) other.clearance = other_clearance;
      rules.classes.push_back(other);
      rules.assignments["SIG"] = {"Other"};
    }
    route::RouterOptions o;
    o.work_budget = 2'000'000;
    o.gpu_device = -1;
    o.time_limit_s = 600;
    o.class_cache_mb = mb;
    return route::Router(lb.board, rules, o).run();
  };
  const std::string board = board_text(
      "  (footprint \"R\" (layer \"F.Cu\") (at 10 5)\n    (property \"Reference\" \"R3\" (at 0 0) (layer \"F.SilkS\"))\n"
      "    (pad \"1\" smd rect (at 0 -2) (size 1 1) (layers \"F.Cu\") (net 1 \"SIG\"))\n"
      "    (pad \"2\" smd rect (at 0 2) (size 1 1) (layers \"F.Cu\") (net 2 \"GND\"))\n  )\n");
  const Files f("class_cache", board, "");
  const auto one = run(f, false, 0, 2048);
  REQUIRE(one.routed == 4);
  CHECK(one.obstacle_caches == 1);
  // Same values: one cache, as if the nets were in one class.
  const auto two = run(f, true, 0, 2048);
  CHECK(two.obstacle_caches == 1);
  CHECK(same_copper(one, two));
  CHECK(two.work.total().fixed_checks == one.work.total().fixed_checks);
  // A rule that reads class names (it never matches, so the copper is the same) keeps them apart.
  const Files g("class_cache_named", board,
                "(version 1)\n(rule \"x\" (condition \"A.NetClass == 'Nope'\") (constraint clearance (min 5mm)))\n");
  const auto named_one = run(g, false, 0, 2048), named_two = run(g, true, 0, 2048);
  CHECK(named_one.obstacle_caches == 1);
  CHECK(named_two.obstacle_caches == 2);
  CHECK(same_copper(named_one, named_two));
  // Different values: two caches. A bound below one chunk frees the other cache on each switch; the run stays deterministic.
  const auto roomy = run(f, true, 250'000, 2048), tight = run(f, true, 250'000, 1e-6), again = run(f, true, 250'000, 1e-6);
  CHECK(roomy.obstacle_caches == 2);
  CHECK(roomy.cache_evictions == 0);
  CHECK(tight.cache_evictions > 0);
  CHECK(tight.routed == 4);
  CHECK(same_copper(tight, again));
  CHECK(tight.cache_evictions == again.cache_evictions);
}

TEST_CASE("inside board: the exact test by raster-row edges equals the every-edge reference", "[geom][route]") {
  // A toothed outline (many edges, some horizontal and some on raster-row boundaries) round the board, the board's own
  // rectangle and a round hole as cut-outs.
  std::string poly = "  (gr_poly (pts";
  for (int k = 0; k <= 24; ++k) poly += " (xy " + std::to_string(-3 + k) + (k % 2 ? " -3.25" : " -4") + ")";
  poly += " (xy 21 6.5)";
  for (int k = 24; k >= 0; k -= 3) poly += " (xy " + std::to_string(-3 + k) + (k % 2 ? " 13.5" : " 14.125") + ")";
  poly += " (xy -3.6 5.05)) (stroke (width 0.1) (type solid)) (fill none) (layer \"Edge.Cuts\"))\n";
  poly += "  (gr_circle (center 10 -1.5) (end 11.2 -1.5) (stroke (width 0.1) (type solid)) (fill none) (layer \"Edge.Cuts\"))\n";
  const Files f("inside_bands", board_text(poly), "");
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  REQUIRE(!obs.outline().empty());
  int inside = 0, outside = 0;
  for (Coord y = -6'000'000; y <= 16'000'000; y += 61'000)
    for (Coord x = -6'000'000; x <= 24'000'000; x += 77'000)
      for (const geom::Point p : {geom::Point{x, y}, geom::Point{x - x % 250'000, y - y % 250'000}, geom::Point{x, y - y % 125'000}}) {
        const bool fast = obs.inside_exact(p);
        REQUIRE(fast == obs.inside_exact_linear(p));
        (fast ? inside : outside) += 1;
      }
  CHECK(inside > 1000);
  CHECK(outside > 1000);
}

TEST_CASE("fixed via codes: the one-pass check equals the per-layer reference", "[rules][route]") {
  // Keepouts (outer wall, via-only), fixed tracks of both nets on several layers, and a physical hole rule.
  const std::string extra = std::string(kOuterWall) +
                            "  (zone (net 0) (net_name \"\") (layers \"B.Cu\") (name \"tc\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
                            "    (min_thickness 0.25) (keepout (tracks allowed) (vias not_allowed) (pads allowed) (copperpour not_allowed) (footprints allowed))\n"
                            "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 13 6) (xy 15 6) (xy 15 8) (xy 13 8))))\n"
                            "  (segment (start 2 8) (end 18 8) (width 0.25) (layer \"In1.Cu\") (net 1))\n"
                            "  (segment (start 5 1) (end 5 9) (width 0.3) (layer \"B.Cu\") (net 2))\n"
                            "  (segment (start 1 1.5) (end 19 1.5) (width 0.2) (layer \"F.Cu\") (net 2))\n";
  const std::string rule =
      "(version 1)\n(rule \"no via in pad\" (constraint physical_hole_clearance (min 0.05mm))\n"
      "  (condition \"A.Type == 'Via' && B.Type == 'Pad' && B.Pad_Type == 'SMD' && B.Reference != 'R2'\"))\n";
  const Files f("vref", board_text(extra), rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  int compared = 0, blocked = 0, coded = 0;
  for (const auto& [d, drill, margin] : {std::tuple<Coord, Coord, Coord>{600'000, 300'000, 0}, {450'000, 200'000, 36'000}}) {
    for (Coord y = -500'000; y <= 10'500'000; y += 130'000)
      for (Coord x = -500'000; x <= 20'500'000; x += 130'000)
        for (model::NetId net : {1, 2}) {
          const geom::Point p{x, y};
          const auto fast = obs.fixed_via_code(p, d, drill, margin, net);
          REQUIRE(fast == obs.fixed_via_code_reference(p, d, drill, margin, net));
          ++compared;
          blocked += fast == route::Obstacles::kBlocked;
          coded += fast > 0;
        }
  }
  // The sample covers every outcome: free, blocked, and legal only for one net.
  CHECK(blocked > 0);
  CHECK(coded > 0);
  CHECK(blocked + coded < compared);
}

TEST_CASE("routed via state: fused single-pass agrees with per-layer reference", "[rules][route]") {
  const Files f("rvref", board_text(""), "");
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  // Add routed tracks on F.Cu and B.Cu plus routed vias across multiple owners (including one removed via).
  lb.board.tracks.push_back(model::Track{{4'000'000, 3'000'000}, {16'000'000, 3'000'000}, 250'000, 0, 1, false, sexpr::kNoNode});
  obs.add_track(static_cast<int>(lb.board.tracks.size() - 1), 0);
  lb.board.tracks.push_back(model::Track{{4'000'000, 5'000'000}, {16'000'000, 5'000'000}, 250'000, 1, 2, false, sexpr::kNoNode});
  obs.add_track(static_cast<int>(lb.board.tracks.size() - 1), 1);
  lb.board.vias.push_back(model::Via{{10'000'000, 4'000'000}, 600'000, 300'000, 0, 1, model::ViaType::Through, 2, false, sexpr::kNoNode});
  obs.add_via(static_cast<int>(lb.board.vias.size() - 1), 1);
  lb.board.vias.push_back(model::Via{{12'000'000, 4'000'000}, 600'000, 300'000, 0, 1, model::ViaType::Through, 1, false, sexpr::kNoNode});
  const int removed_via = obs.add_via(static_cast<int>(lb.board.vias.size() - 1), 2);
  obs.remove_item(removed_via);

  const std::vector<std::uint8_t> unrip = {0, 1, 0};  // owner 1 is unrippable
  int s0 = 0, s1 = 0, s2 = 0;
  for (const bool with_unrip : {false, true}) {
    const route::Obstacles::ScopedUnrippable guard(obs, with_unrip ? &unrip : nullptr);
    for (const bool soft : {false, true}) {
      for (const model::LayerMask mask : {model::LayerMask{1}, model::LayerMask{2}, model::LayerMask{3}}) {
        for (Coord y = 2'000'000; y <= 6'000'000; y += 250'000)
          for (Coord x = 8'000'000; x <= 14'000'000; x += 250'000)
            for (model::NetId net : {1, 2}) {
              const geom::Shape s = geom::Shape::point({x, y}, 300'000);
              const int fast = obs.routed_via_state(s, mask, net, soft, 150'000);
              const int ref = obs.routed_via_state_reference(s, mask, net, soft, 150'000);
              REQUIRE(fast == ref);
              s0 += fast == 0;
              s1 += fast == 1;
              s2 += fast == 2;
            }
      }
    }
  }
  CHECK(s0 > 0);
  CHECK(s1 > 0);
  CHECK(s2 > 0);
}

TEST_CASE("fixed via codes: one-pass and per-layer paths agree with soft zones and vias off pads", "[rules][route][planes]") {
  // The one-pass check repeats fixed_code's copper loop, so the plane-aware options (doc 05 §26) must act in both.
  const std::string path = std::string(TM_SOURCE_DIR) + "/tests/boards/plane_smd/plane_smd.kicad_pcb";
  if (!fs::exists(path)) SKIP("board missing: " + path);
  auto lb = io::read_board_file(path);
  const auto rules = io::read_design_rules(path);
  const geom::Box box = lb.board.edge_bbox();
  REQUIRE(!box.empty());
  const auto nets = static_cast<model::NetId>(lb.board.nets.size());
  for (const auto& [soft, off_pads, exempt] : {std::tuple<bool, bool, bool>{false, false, false}, {true, false, false}, {false, true, false},
                                               {true, true, false}, {true, true, true}}) {
    route::Obstacles obs(lb.board, rules);
    obs.set_soft_zones(soft);
    obs.set_vias_off_pads(off_pads, 2'000'000);
    obs.set_pad_via_exempt(exempt);
    int compared = 0, blocked = 0, differs = 0;
    route::Obstacles base(lb.board, rules);  // the same without vias off pads
    base.set_soft_zones(soft);
    auto compare = [&](geom::Point p, model::NetId net) {
      const auto fast = obs.fixed_via_code(p, 450'000, 200'000, 0, net);
      REQUIRE(fast == obs.fixed_via_code_reference(p, 450'000, 200'000, 0, net));
      ++compared;
      blocked += fast == route::Obstacles::kBlocked;
      differs += fast != base.fixed_via_code(p, 450'000, 200'000, 0, net);
    };
    for (Coord y = box.y0 - 300'000; y <= box.y1 + 300'000; y += 370'000)
      for (Coord x = box.x0 - 300'000; x <= box.x1 + 300'000; x += 370'000)
        for (model::NetId net = 1; net < nets; net += std::max<model::NetId>(1, nets / 3)) compare({x, y}, net);
    // A via of the pad's own net in each pad: where "vias off pads" decides.
    for (const auto& pd : lb.board.pads)
      if (pd.net > 0) compare(pd.pos, pd.net);
    CAPTURE(soft, off_pads, exempt);
    CHECK(blocked > 0);
    // Not vacuous: hard plane fills block every via on this board, soft ones do not; vias off pads then changes
    // answers in the pads, and the exemption cancels it.
    CHECK((blocked < compared) == soft);
    CHECK((differs > 0) == (soft && off_pads && !exempt));
  }
}

TEST_CASE("zone fills: indexed and linear obstacle tests agree", "[rules][route][planes]") {
  // A GND fill on F.Cu and In1.Cu with 160 teeth along one side and a notch cut into the other, so probes meet
  // concave corners, short edges and the inside of the fill. A physical hole rule sends via holes through the fill too.
  std::string pts = "(xy 6 7) (xy 9.5 7) (xy 9.5 5) (xy 10.5 5) (xy 10.5 7) (xy 14 7) (xy 14 3)";
  for (int k = 1; k < 160; ++k) pts += " (xy " + std::to_string(14.0 - 0.05 * k) + (k % 2 ? " 3.2)" : " 3)");
  pts += " (xy 6 3)";
  const std::string fill =
      "  (zone (net 2) (net_name \"GND\") (layers \"F.Cu\" \"In1.Cu\") (name \"gnd\") (hatch edge 0.5) (connect_pads (clearance 0.2))\n"
      "    (min_thickness 0.25) (fill yes (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts " + pts + "))\n"
      "    (filled_polygon (layer \"F.Cu\") (pts " + pts + ")) (filled_polygon (layer \"In1.Cu\") (pts " + pts + ")))\n";
  const std::string rule = "(version 1)\n(rule \"holes\" (constraint physical_hole_clearance (min 0.4mm)))\n";
  const Files f("fills", board_text(fill), rule), g("nofill", board_text(""), rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  auto lb0 = io::read_board_file(g.pcb.string());
  const auto rules0 = io::read_design_rules(g.pcb.string());
  route::Obstacles obs(lb.board, rules), ref(lb.board, rules), none(lb0.board, rules0);
  ref.set_linear_zone_tests(true);
  int compared = 0, blocked = 0, by_fill = 0;
  for (Coord y = 2'000'000; y <= 8'000'000; y += 61'000)
    for (Coord x = 5'000'000; x <= 15'000'000; x += 67'000)
      for (model::NetId net : {1, 2}) {
        const geom::Point p{x, y}, q{x + 370'000, y + 230'000};
        for (int l : {0, 1}) {
          const int seg = obs.segment_state(p, q, l, 250'000, net, false);
          REQUIRE(seg == ref.segment_state(p, q, l, 250'000, net, false));
          REQUIRE(obs.disk_state(p, l, 125'000, net, 0, false) == ref.disk_state(p, l, 125'000, net, 0, false));
          REQUIRE(obs.fixed_code(p, l, 125'000, 0, net) == ref.fixed_code(p, l, 125'000, 0, net));
          REQUIRE(obs.fixed_code(p, l, 300'000, 0, net, true) == ref.fixed_code(p, l, 300'000, 0, net, true));
          blocked += seg == 2;
          by_fill += seg != none.segment_state(p, q, l, 250'000, net, false);
          ++compared;
        }
        REQUIRE(obs.via_state(p, 600'000, 300'000, net, 0, false) == ref.via_state(p, 600'000, 300'000, net, 0, false));
        REQUIRE(obs.fixed_via_code(p, 600'000, 300'000, 0, net) == ref.fixed_via_code(p, 600'000, 300'000, 0, net));
      }
  // Not vacuous: the fill decides many answers, and some probes stay free.
  CHECK(by_fill > compared / 10);
  CHECK(blocked < compared);
}

TEST_CASE("disallow rules the router cannot apply are named in the rule warnings", "[rules]") {
  const std::string area =
      "  (zone (net 0) (net_name \"\") (layers \"F.Cu\") (name \"noroute\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 9 0) (xy 11 0) (xy 11 10) (xy 9 10))))\n";
  const std::string rules = std::string(kInnerGndOnly) +
                            "(rule \"by area\" (condition \"A.intersectsArea('noroute')\") (constraint disallow track via))\n"
                            "(rule \"broken\" (condition \"A.NetName != 'GND' &&& (\") (constraint disallow track))\n"
                            "(rule \"odd property\" (condition \"A.Frobnicate == 3\") (constraint disallow track))\n";
  const Files f("warn", board_text(area), rules);
  const auto lb = io::read_board_file(f.pcb.string());
  const auto dr = io::read_design_rules(f.pcb.string());
  const drc::RuleEngine re(lb.board, dr);
  auto names = [&](const std::string& rule) {
    return std::any_of(re.warnings().begin(), re.warnings().end(), [&](const std::string& w) { return w.find("rule '" + rule + "'") != std::string::npos; });
  };
  CHECK(names("broken"));
  CHECK(names("odd property"));
  CHECK_FALSE(names("inner GND only"));  // applied by the router as a layer mask
  CHECK_FALSE(names("by area"));         // applied by the router to each new track and via
  CHECK(re.positional_disallow());
  // The per-net masks are unchanged: the area rule is not a rule about whole layers.
  for (int l = 0; l < 4; ++l) CHECK(re.track_allowed(1, l) == (l == 0 || l == 3));
  CHECK(re.via_allowed(1));
}

TEST_CASE("DRC reports disallowed tracks and vias in pads as KiCad does", "[rules][drc]") {
  const std::string copper =
      "  (segment (start 6 3) (end 14 3) (width 0.25) (layer \"In1.Cu\") (net 1))\n"
      "  (segment (start 6 7) (end 14 7) (width 0.25) (layer \"In2.Cu\") (net 2))\n"
      "  (via (at 4 3) (size 0.6) (drill 0.3) (layers \"F.Cu\" \"B.Cu\") (net 1))\n";
  const std::string rules = std::string(kInnerGndOnly) +
                            "(rule \"no via in pad\" (constraint physical_hole_clearance (min 0.05mm))\n"
                            "  (condition \"A.Type == 'Via' && B.Type == 'Pad' && B.Pad_Type == 'SMD'\"))\n";
  auto count = [](const drc::DrcReport& r, const std::string& type) {
    int n = 0;
    for (const auto& v : r.violations) n += v.type == type;
    return n;
  };
  const Files plain("drc_plain", board_text(copper), "");
  const auto lb0 = io::read_board_file(plain.pcb.string());
  const auto r0 = drc::run_drc(lb0.board, io::read_design_rules(plain.pcb.string()));
  CHECK(count(r0, "items_not_allowed") == 0);
  CHECK(count(r0, "hole_clearance") == 0);

  const Files ruled("drc_ruled", board_text(copper), rules);
  const auto lb = io::read_board_file(ruled.pcb.string());
  const auto r = drc::run_drc(lb.board, io::read_design_rules(ruled.pcb.string()));
  CHECK(count(r, "items_not_allowed") == 1);  // the SIG track on In1; the GND track on In2 is allowed
  CHECK(count(r, "hole_clearance") == 1);     // the via in R1's SIG pad (same net)
}

namespace {
const char* kParityCopper =
    "(segment (start 6 3) (end 9 3) (width 0.2) (layer \"F.Cu\") (net 1))\n"
    "(segment (start 6 5) (end 9 5) (width 0.25) (layer \"F.Cu\") (net 1))\n"
    "(segment (start 6 7) (end 9 7) (width 0.4) (layer \"B.Cu\") (net 2))\n"
    "(via (at 12 3) (size 0.8) (drill 0.4) (layers \"F.Cu\" \"B.Cu\") (net 1))\n"
    "(via blind (at 12 5) (size 0.8) (drill 0.4) (layers \"F.Cu\" \"In1.Cu\") (net 1))\n"
    "(via blind (at 12 7) (size 0.8) (drill 0.4) (layers \"In1.Cu\" \"In2.Cu\") (net 1))\n"
    "(via micro (at 14 7) (size 0.8) (drill 0.4) (layers \"F.Cu\" \"In1.Cu\") (net 1))\n";

std::string parity_rule(const std::string& condition, const std::string& items = "track",
                        const std::string& severity = "", const std::string& name = "parity") {
  return "(rule \"" + name + "\" (condition \"" + condition + "\") (constraint disallow " + items + ")" +
         (severity.empty() ? "" : " (severity " + severity + ")") + ")\n";
}

int parity_hits(const std::string& condition, const std::string& items = "track") {
  const Files f("parity", board_text(kParityCopper), parity_rule(condition, items));
  const auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const drc::RuleEngine engine(lb.board, rules);
  const auto copper = drc::build_copper(lb.board);
  int hits = 0;
  for (const auto& it : copper.items) {
    bool hit = false;
    for (int layer = 0; layer < lb.board.copper_count(); ++layer)
      if (it.layers & model::layer_bit(layer)) hit = hit || engine.disallowed(it, layer).has_value();
    hits += hit;
  }
  return hits;
}

// A new 0.25 mm F.Cu track end or 0.6 mm through via of SIG at `p`, as the router asks about it.
drc::CopperItem probe(drc::ItemKind kind, geom::Point p) {
  drc::CopperItem it;
  it.kind = kind;
  it.net = 1;
  it.width = kind == drc::ItemKind::Via ? 600'000 : 250'000;
  it.layers = kind == drc::ItemKind::Via ? model::LayerMask{0xF} : model::layer_bit(0);
  it.shapes = {geom::Shape::point(p, it.width / 2)};
  it.box = it.shapes[0].box;
  it.pos = p;
  return it;
}
}  // namespace

TEST_CASE("router rule probes: bound selectors and box prefilters agree with the direct geometry tests", "[rules][route]") {
  // A concave F.Cu rule area and a front courtyard on a flipped and an unflipped footprint, probed on a grid.
  const std::string extra =
      "  (zone (net 0) (net_name \"\") (layers \"F.Cu\") (name \"noroute\") (hatch edge 0.5) (connect_pads (clearance 0))\n"
      "    (min_thickness 0.25) (keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))\n"
      "    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 7 1) (xy 11 1) (xy 11 3) (xy 9 3) (xy 9 6) (xy 7 6))))\n"
      "  (footprint \"U\" (layer \"F.Cu\") (at 12 7)\n    (property \"Reference\" \"U1\" (at 0 0) (layer \"F.SilkS\"))\n"
      "    (fp_rect (start -1.5 -1.5) (end 1.5 1.5) (layer \"F.CrtYd\") (stroke (width 0.05) (type solid)))\n  )\n"
      "  (footprint \"U\" (layer \"B.Cu\") (at 12 2)\n    (property \"Reference\" \"U2\" (at 0 0) (layer \"B.SilkS\"))\n"
      "    (fp_rect (start -1.5 -1.5) (end 1.5 1.5) (layer \"B.CrtYd\") (stroke (width 0.05) (type solid)))\n  )\n";
  const Files f("prefilter", board_text(extra), "");
  const auto lb = io::read_board_file(f.pcb.string());
  const auto base = io::read_design_rules(f.pcb.string());
  const auto courtyards = drc::build_courtyards(lb.board);
  const model::Zone* area = nullptr;
  for (const auto& z : lb.board.zones)
    if (z.name == "noroute") area = &z;
  REQUIRE(area);
  struct Case {
    const char* condition;
    std::function<bool(const drc::CopperItem&)> reference;
  };
  const std::vector<Case> cases = {
      {"A.intersectsArea('nor*')", [&](const drc::CopperItem& it) { return drc::area_matches(it, *area, false); }},
      {"A.enclosedByArea('noroute')", [&](const drc::CopperItem& it) { return drc::area_matches(it, *area, true); }},
      {"A.intersectsFrontCourtyard('U?')", [&](const drc::CopperItem& it) { return drc::courtyard_matches(it, courtyards, "U?", "intersectsFrontCourtyard"); }},
  };
  for (const auto& c : cases) {
    auto rules = base;
    rules.custom = {model::CustomRule{"probe", c.condition, "", "", {model::Constraint{"disallow", std::nullopt, std::nullopt, std::nullopt, {"track", "via"}}}}};
    const drc::RuleEngine engine(lb.board, rules);
    REQUIRE(engine.positional_disallow());
    int hits = 0, n = 0;
    for (Coord x = 5'000'000; x <= 15'000'000; x += 370'000)
      for (Coord y = 0; y <= 10'000'000; y += 370'000)
        for (const auto kind : {drc::ItemKind::Track, drc::ItemKind::Via}) {
          const auto it = probe(kind, {x, y});
          const bool expected = c.reference(it);
          CHECK(engine.probe_disallowed(it) == expected);
          hits += expected;
          ++n;
        }
    CHECK(hits > 0);
    CHECK(hits < n);
  }
}

TEST_CASE("KiCad rule numbers retain units, fractional nanometres and comparison precision", "[rules][drc]") {
  // KiCad 10.0.3: width_gt_mm, width_eq_mil, literal_mm_mil and fractional_nm_*.
  CHECK(parity_hits("A.Width > 0.3mm") == 1);
  CHECK(parity_hits("A.Width >= 0.25mm") == 2);
  CHECK(parity_hits("A.Width < 0.25mm") == 1);
  CHECK(parity_hits("A.Width <= 0.25mm") == 2);
  CHECK(parity_hits("A.Width == 9.84251968503937mil") == 1);
  CHECK(parity_hits("1mm == 39.37007874015748mil") == 3);
  CHECK(parity_hits("0.0000001mm > 0mm") == 3);
  CHECK(parity_hits("0.0000001mm != 0mm") == 3);
  CHECK(parity_hits("A.Width == 0.0000001mm") == 0);
  CHECK(parity_hits("A.Width > 0.01in") == 1);
  CHECK(parity_hits("A.Width == 0.25 mm") == 1);
  CHECK(parity_hits("A.Width == 250000deg") == 1);
  CHECK(parity_hits("A.Width == 250fs") == 1);
  CHECK(parity_hits("A.Width == 0.25ps") == 1);
  CHECK(parity_hits("1ps == 1000fs") == 3);
  CHECK(parity_hits("A.Width == 0.25MM || A.NetName == 'SIG'") == 0);
  CHECK(parity_hits("A.Width > 250um || A.NetName == 'SIG'") == 0);
}

TEST_CASE("KiCad rule compilation drops lone unitless literals and unknown symbols structurally", "[rules][drc]") {
  // KiCad 10.0.3: width unitless OR probes and unknown_short_circuit drop the whole rule.
  for (const auto* condition : {"A.Width == 0.25", "A.Width != 0.25", "A.Width > 0.25",
                               "A.Width > 0.25 || A.NetName == 'SIG'",
                               "A.NetName == 'SIG' || A.Foo == 1mm",
                               "A.NetName == 'SIG' || A.notAFunction()",
                               "A.Parent.Reference == 'R1'", "Parent.Reference == 'R1'"}) {
    CAPTURE(condition);
    CHECK(parity_hits(condition, "track pad via") == 0);
    const Files f("drop", board_text(kParityCopper), parity_rule(condition));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    REQUIRE_FALSE(engine.warnings().empty());
    CHECK(engine.warnings().front().find("rule 'parity'") != std::string::npos);
    CHECK(engine.track_allowed(1, 0));
  }
  CHECK(parity_hits("L == 'F.Cu'") == 0);
  CHECK(parity_hits("A.NetName == 'SIG") == 2);
}

TEST_CASE("KiCad quoted numbers stay strings, while pad dimensions and positions use nanometres", "[rules][drc]") {
  // KiCad 10.0.3: size_x_quoted and quoted Width probes are valid type mismatches, not dimensional conversion.
  CHECK(parity_hits("A.Width == '0.25mm'") == 0);
  CHECK(parity_hits("A.Width != '0.25mm'") == 3);
  CHECK(parity_hits("A.Width > '0.25mm'") == 3);
  CHECK(parity_hits("A.Size_X == 1mm", "pad") == 4);
  CHECK(parity_hits("A.Size_Y == 1mm", "pad") == 4);
  CHECK(parity_hits("A.Size_X == '1mm'", "pad") == 0);
  // KiCad 10.0.3: position_x excludes tracks; pad anchors are absolute, not footprint origins.
  CHECK(parity_hits("A.Position_X > 10mm", "track pad via") == 6);
  CHECK(parity_hits("A.Position_Y == 3mm", "track pad via") == 3);
  CHECK(parity_hits("A.Position_X != 0mm", "track pad via") == 8);
  // The router evaluates both on each new track or via: pad sizes never match one, positions match vias only.
  for (const auto* condition : {"A.Size_X == 1mm", "A.Position_X > 10mm"}) {
    const Files f("positional", board_text(kParityCopper), parity_rule(condition, "track via"));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    CHECK(engine.track_allowed(1, 0));
    CHECK(engine.via_allowed(1));
    CHECK(engine.positional_disallow());
    const bool by_position = std::string(condition).find("Position") != std::string::npos;
    CHECK(engine.probe_disallowed(probe(drc::ItemKind::Via, {12'000'000, 5'000'000})) == by_position);
    CHECK_FALSE(engine.probe_disallowed(probe(drc::ItemKind::Via, {8'000'000, 5'000'000})));
    CHECK_FALSE(engine.probe_disallowed(probe(drc::ItemKind::Track, {12'000'000, 5'000'000})));  // tracks have no position
  }
}

TEST_CASE("KiCad rule Layer is the item layer and blind and buried disallow use the span", "[rules][drc]") {
  // KiCad 10.0.3: item_layer_front/back/inequality exclude all vias, unlike existsOnLayer.
  CHECK(parity_hits("A.Layer == 'F.Cu'", "track pad via") == 6);
  CHECK(parity_hits("A.Layer != 'F.Cu'", "track pad via") == 1);
  CHECK(parity_hits("A.existsOnLayer('F.Cu')", "track pad via") == 9);
  // KiCad 10.0.3: subtype_blind_via/buried_via each select one distinct span; micro stays separate.
  CHECK(parity_hits("true", "blind_via") == 1);
  CHECK(parity_hits("true", "buried_via") == 1);
  CHECK(parity_hits("true", "micro_via") == 1);
  CHECK(parity_hits("true", "through_via") == 1);
}

TEST_CASE("KiCad disallow severity follows later typed rules without clearing other item types", "[rules][drc]") {
  // KiCad 10.0.3: later_ignore clears its tracks; earlier_ignore does not; different disallow types accumulate.
  const std::string ban = parity_rule("true", "track via", "", "ban");
  const std::string ignore = parity_rule("A.NetName == 'SIG'", "track via", "ignore", "exception");
  for (const bool later : {false, true}) {
    const Files f("priority", board_text(kParityCopper), later ? ban + ignore : ignore + ban);
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    CHECK(engine.track_allowed(1, 0) == later);
    CHECK(engine.via_allowed(1) == later);
    CHECK_FALSE(engine.track_allowed(2, 3));
    const auto copper = drc::build_copper(lb.board);
    int hits = 0;
    for (const auto& it : copper.items) hits += engine.disallowed(it, 0).has_value();
    CHECK(hits == (later ? 1 : 7));
  }
  const Files f("typed_priority", board_text(kParityCopper),
                parity_rule("true") + parity_rule("true", "via", "ignore", "only vias"));
  const auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const drc::RuleEngine engine(lb.board, rules);
  CHECK_FALSE(engine.track_allowed(1, 0));
  CHECK(engine.via_allowed(1));
}

TEST_CASE("KiCad multilayer pad Layer and transformed pad anchors follow their footprint", "[rules][drc]") {
  // KiCad 10.0.3: item_layer_pad_* and position_anchor_* pin PTH side and absolute shifted/rotated pad centres.
  const std::string extra =
      "(footprint \"P\" (layer \"F.Cu\") (at 10 10)\n"
      " (property \"Reference\" \"P1\" (at 0 0) (layer \"F.SilkS\"))\n"
      " (pad \"1\" thru_hole rect (at 2 0) (size 2 1) (drill 0.4) (layers \"*.Cu\") (net 1 \"SIG\")))\n"
      "(footprint \"P\" (layer \"B.Cu\") (at 10 15)\n"
      " (property \"Reference\" \"P2\" (at 0 0) (layer \"B.SilkS\"))\n"
      " (pad \"1\" thru_hole rect (at 0 0) (size 2 1) (drill 0.4) (layers \"*.Cu\") (net 1 \"SIG\")))\n"
      "(footprint \"P\" (layer \"F.Cu\") (at 10 10 90)\n"
      " (property \"Reference\" \"P3\" (at 0 0) (layer \"F.SilkS\"))\n"
      " (pad \"1\" smd rect (at 2 0 90) (size 2 1) (layers \"F.Cu\") (net 1 \"SIG\")))\n";
  for (const auto& [condition, reference] : {
           std::pair{"A.Layer == 'F.Cu'", "P1"}, {"A.Layer == 'B.Cu'", "P2"},
           {"A.Position_X == 12mm", "P1"}, {"A.Position_Y == 8mm", "P3"}}) {
    const Files f("pad_anchor", board_text(extra), parity_rule(condition, "pad"));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    const auto copper = drc::build_copper(lb.board);
    bool found = false;
    for (const auto& item : copper.items)
      if (item.kind == drc::ItemKind::Pad && lb.board.footprints[static_cast<std::size_t>(item.footprint)].reference == reference) {
        found = true;
        for (int layer = 0; layer < 4; ++layer) CHECK(engine.disallowed(item, layer).has_value());
      }
    REQUIRE(found);
  }
  CHECK(parity_hits("A.Position_X <= 0mm", "track pad via") == 3);
  CHECK(parity_hits("A.Position_X == 0mm", "track pad via") == 0);
  CHECK(parity_hits("A.Width == 250000 || 1mm == 0mm") == 1);
  CHECK(parity_hits("A.Width > 0.25 || 1mm == 0mm") == 3);
}

TEST_CASE("KiCad rule operators: || binds tighter than &&, and ! tighter than comparisons", "[rules][drc]") {
  // KiCad 10.0.6: precedence_and_or, precedence_or_and, precedence_mixed, precedence_not_*.
  // Tracks: SIG 0.2 mm and 0.25 mm on F.Cu, GND 0.4 mm on B.Cu.
  CHECK(parity_hits("A.NetName == 'GND' && A.Width > 0.3mm || A.NetName == 'SIG'") == 1);   // GND && (wide || SIG)
  CHECK(parity_hits("A.NetName == 'SIG' || A.NetName == 'GND' && A.Layer == 'B.Cu'") == 1);  // (SIG || GND) && B.Cu
  CHECK(parity_hits("A.NetName == 'SIG' || (A.NetName == 'GND' && A.Layer == 'B.Cu')") == 3);
  CHECK(parity_hits("A.NetName == 'GND' || A.NetName == 'SIG' && A.Width > 0.22mm || A.Layer == 'B.Cu'") == 2);
  CHECK(parity_hits("!A.NetName == 'SIG'") == 0);  // (!A.NetName) == 'SIG'
  CHECK(parity_hits("!A.NetName != 'SIG'") == 3);
  CHECK(parity_hits("!(A.NetName == 'SIG')") == 1);
  CHECK(parity_hits("!A.existsOnLayer('F.Cu') && A.NetName == 'GND'") == 1);
}

TEST_CASE("KiCad rule Width is a track property: undefined for pads and vias", "[rules][drc]") {
  // KiCad 10.0.6: width_non_track_*. Four pads, tracks of 0.2, 0.25 and 0.4 mm, four 0.8 mm vias.
  CHECK(parity_hits("A.Width == 0mm", "track pad via") == 0);
  CHECK(parity_hits("A.Width == 0.8mm", "track pad via") == 0);   // not the via diameter
  CHECK(parity_hits("A.Width != 0.25mm", "track pad via") == 2);  // undefined: != is false too
  CHECK(parity_hits("A.Width > 0.5mm", "track pad via") == 0);
  CHECK(parity_hits("A.Width < 0.3mm", "track pad via") == 10);   // undefined compares as 0: 2 tracks, all pads and vias
}

TEST_CASE("KiCad rule numbers: exact equality and plain decimal literals", "[rules][drc]") {
  // KiCad 10.0.6: number_inexact_*, number_leading_dot, number_exponent, number_plus_sign, number_negative.
  const std::string copper =
      "(segment (start 6 3) (end 9 3) (width 1.001) (layer \"F.Cu\") (net 1))\n"
      "(segment (start 6 5) (end 9 5) (width 0.02794) (layer \"F.Cu\") (net 1))\n"
      "(segment (start 6 7) (end 9 7) (width 0.4) (layer \"F.Cu\") (net 1))\n";
  const auto hits = [&](const std::string& condition) {
    const Files f("numbers", board_text(copper), parity_rule(condition));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    const auto items = drc::build_copper(lb.board);
    int n = 0;
    for (const auto& it : items.items) n += engine.disallowed(it, 0).has_value();
    return n;
  };
  // 1.001 * 1e6 is 1000999.9999999999 and 1.1 * 25400 is 27940.000000000004 in double precision; KiCad compares
  // them exactly with the tracks' 1001000 nm and 27940 nm.
  CHECK(hits("A.Width == 1.001mm") == 0);
  CHECK(hits("A.Width != 1.001mm") == 3);
  CHECK(hits("A.Width > 1.001mm") == 1);
  CHECK(hits("A.Width == 1.1mil") == 0);
  CHECK(hits("A.Width >= 1.1mil") == 2);
  CHECK(hits("A.Width == 0.4mm") == 1);
  // Not numbers in KiCad: the rule is dropped.
  CHECK(hits("A.Width > .3mm") == 0);
  CHECK(hits("A.Width > 3e-1mm") == 0);
  CHECK(hits("A.Width > 0x1mm") == 0);
  CHECK(hits("A.Width > +0.3mm") == 2);
  CHECK(hits("A.Width > -1mm") == 3);
  CHECK(hits("A.Width > 0.mm") == 3);
}

TEST_CASE("A courtyard that cannot be read is warned about when a rule asks for courtyards", "[rules][drc]") {
  // Rule 6: the open outline of X1 never matches, which the user must be told.
  const std::string open_courtyard =
      "(footprint \"X\" (layer \"F.Cu\") (at 10 5)\n"
      " (property \"Reference\" \"X1\" (at 0 0) (layer \"F.SilkS\"))\n"
      " (fp_line (start -1 -1) (end 1 -1) (stroke (width 0.05) (type solid)) (layer \"F.CrtYd\"))\n"
      " (fp_line (start 1 -1) (end 1 1) (stroke (width 0.05) (type solid)) (layer \"F.CrtYd\"))\n"
      " (pad \"1\" smd rect (at 0 0) (size 0.5 0.5) (layers \"F.Cu\") (net 1 \"SIG\")))\n";
  const auto warned = [&](const std::string& condition) {
    const Files f("courtyard_warning", board_text(open_courtyard), parity_rule(condition));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    return std::any_of(engine.warnings().begin(), engine.warnings().end(), [](const auto& w) {
      return w.find("courtyard outline of X1 (F.CrtYd)") != std::string::npos;
    });
  };
  CHECK(warned("A.intersectsCourtyard('X1')"));
  CHECK(warned("A.intersectsFrontCourtyard('*')"));
  CHECK_FALSE(warned("A.NetName == 'SIG'"));  // courtyards are not built for rules that do not use them
}

TEST_CASE("Rules with a KiCad function TraceMaker does not evaluate are kept, unknown symbols drop the rule", "[rules][drc]") {
  // KiCad 10.0.6: kicad_function_*. hasNetclass() was one of them until D147 and the cases keep it (no class 'x'). KiCad applies these rules, so dropping them would hide what the rest of the
  // condition selects (before D80 they were evaluated the same way, without a warning).
  CHECK(parity_hits("A.NetName == 'SIG' || A.hasNetclass('x')") == 2);
  CHECK(parity_hits("A.NetName == 'SIG' || A.fromTo('a', 'b')") == 2);
  CHECK(parity_hits("A.hasNetclass('x')") == 0);  // evaluated since D147: no class of that name
  CHECK(parity_hits("A.NetName == 'SIG' && A.hasNetclass('Default')") == 2);
  CHECK(parity_hits("A.NetName == 'SIG' && A.hasNetclass('default')") == 0);
  CHECK(parity_hits("A.NetName == 'SIG' && !A.isMicroVia()") == 0);  // a disallow never fires through the unknown call
  CHECK(parity_hits("A.NetName == 'SIG' || A.isThroughVia()") == 0);  // not a KiCad function: rule dropped
  {
    const Files f("kicad_function", board_text(kParityCopper), parity_rule("A.NetName == 'SIG' || A.fromTo('a', 'b')"));
    const auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    const drc::RuleEngine engine(lb.board, rules);
    CHECK_FALSE(engine.track_allowed(1, 0));  // the router honours the branch that can be evaluated
    CHECK(engine.track_allowed(2, 0));
    CHECK(std::any_of(engine.warnings().begin(), engine.warnings().end(), [](const auto& w) {
      return w.find("rule 'parity'") != std::string::npos && w.find("fromTo()") != std::string::npos &&
             w.find("taken as false") != std::string::npos;
    }));
  }
  // A clearance rule: KiCad and the engine before D80 hold SIG against GND to 1 mm.
  const Files f("kicad_function_clearance", board_text(kParityCopper),
                "(version 1)\n(rule \"wide\" (condition \"(A.NetName == 'SIG' && B.NetName == 'GND') || A.hasNetclass('x')\")"
                " (constraint clearance (min 1mm)))\n");
  const auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const drc::RuleEngine engine(lb.board, rules);
  const auto copper = drc::build_copper(lb.board);
  const drc::CopperItem* sig = nullptr;
  const drc::CopperItem* gnd = nullptr;
  for (const auto& it : copper.items) {
    if (it.kind != drc::ItemKind::Track) continue;
    (it.net == 1 ? sig : gnd) = &it;
  }
  REQUIRE(sig);
  REQUIRE(gnd);
  CHECK(engine.clearance(*sig, *gnd, 0) == 1'000'000);
  CHECK(engine.clearance(*sig, *sig, 0) < 1'000'000);
}

TEST_CASE("constraint flags in brackets: within_diff_pairs is kept, anything else without a value is warned about", "[rules]") {
  const std::string dru =
      "(version 1)\n"
      "(rule \"pair skew\" (constraint skew (max 0.1mm) (within_diff_pairs)))\n"
      "(rule \"no value\" (constraint skew (max)))\n"
      "(rule \"unknown flag\" (constraint length (min 10mm) (some_new_flag)))\n";
  const Files f("flags", board_text(""), dru);
  const auto rules = io::read_design_rules(f.pcb.string());
  REQUIRE(rules.custom.size() == 3);
  const auto& pair = rules.custom[0].constraints.front();
  CHECK(pair.max == std::optional<Coord>(100'000));
  CHECK(pair.items == std::vector<std::string>{"within_diff_pairs"});
  CHECK_FALSE(rules.custom[1].constraints.front().max.has_value());
  CHECK(rules.custom[1].constraints.front().items.empty());
  CHECK(rules.custom[2].constraints.front().items.empty());
  auto warned = [&](const std::string& text) {
    return std::any_of(rules.warnings.begin(), rules.warnings.end(), [&](const std::string& w) { return w.find(text) != std::string::npos; });
  };
  CHECK_FALSE(warned("pair skew"));
  CHECK(warned("rule 'no value': cannot read value of max"));
  CHECK(warned("rule 'unknown flag': cannot read value of some_new_flag"));
}

// WholeBoard's JLCPCB limits (wholeboard/kicad/dru.py): manufacturing minimums the router does not read per
// point, a clearance rule on item types and a rule whose condition uses Net, which TraceMaker cannot read.
const char* kFabLimits =
    "(version 1)\n"
    "(rule \"Track width\" (constraint track_width (min 0.09mm)))\n"
    "(rule \"Copper clearance\" (condition \"A.Type != 'Zone' && B.Type != 'Zone'\") (constraint clearance (min 0.09mm)))\n"
    "(rule \"Via drill\" (condition \"A.Type == 'Via'\") (constraint hole_size (min 0.16mm)))\n"
    "(rule \"Via annular ring\" (condition \"A.Type == 'Via'\") (constraint annular_width (min 0.05mm)))\n"
    "(rule \"Hole to hole\" (condition \"!(A.Type == 'Via' && B.Type == 'Via') && A.Net != B.Net\")\n"
    "  (constraint hole_to_hole (min 0.5mm)))\n"
    "(rule \"Hole to copper\" (constraint hole_clearance (min 0.254mm)))\n"
    "(rule \"Copper to board edge\" (constraint edge_clearance (min 0.3mm)))\n"
    "(rule \"Silkscreen to pads\" (layer outer) (condition \"A.Type == 'Pad' && (B.Type == 'Text' || B.Type == 'Graphic')\")\n"
    "  (constraint silk_clearance (min 0.15mm)))\n";

TEST_CASE("Rules the cache judges as the exact check does keep the per-class cache (D139)", "[rules][route]") {
  auto exact = [](const std::string& name, const std::string& dru) {
    const Files f(name, board_text(""), dru);
    auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    return route::Obstacles(lb.board, rules).needs_exact_routing();
  };
  CHECK_FALSE(exact("fab_limits", kFabLimits));
  CHECK_FALSE(exact("class_clearance", "(version 1)\n(rule \"c\" (condition \"A.NetClass == 'Default'\") (constraint clearance (min 0.3mm)))\n"));
  // Nets of one class told apart: the cache's stand-in net would be judged for all of them.
  CHECK(exact("net_clearance", "(version 1)\n(rule \"c\" (condition \"A.NetName == 'SIG'\") (constraint clearance (min 0.3mm)))\n"));
  CHECK(exact("pair_clearance", "(version 1)\n(rule \"c\" (condition \"A.inDiffPair('*')\") (constraint clearance (min 0.3mm)))\n"));
}

TEST_CASE("A clearance rule for vias: cached via codes probe a via, as via_state does", "[rules][route]") {
  // 1 mm from vias only. A SIG via (0.6 mm) at (4, 8.3) is 0.5 mm from R1's GND pad (y 6.5..7.5); a track is not.
  const Files f("via_clearance", board_text(""),
                "(version 1)\n(rule \"via keep\" (condition \"A.Type == 'Via'\") (constraint clearance (min 1mm)))\n");
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  REQUIRE_FALSE(obs.needs_exact_routing());
  const geom::Point p{4'000'000, 8'300'000};
  const Coord d = 600'000, drill = 300'000;
  auto blocks_sig = [](std::int32_t code) { return code != route::Obstacles::kFree && code != 1; };
  CHECK(obs.via_state(p, d, drill, 1, 0, false) == 2);
  CHECK(blocks_sig(obs.fixed_via_code(p, d, drill, 0, 1)));
  CHECK(blocks_sig(obs.fixed_via_code_reference(p, d, drill, 0, 1)));
  CHECK(obs.disk_state(p, 0, 125'000, 1, 0, false) == 0);  // tracks keep the class clearance
  CHECK(obs.fixed_code(p, 0, 125'000, 0, 1) == route::Obstacles::kFree);
}

TEST_CASE("Pad_Number and Pin_Name conditions are evaluated: a clearance rule for pad 2 only", "[rules][route]") {
  // R1's pad 1 is SIG at (4, 3), its pad 2 GND at (4, 7); both 1 mm square.
  const std::string rule =
      "(version 1)\n(rule \"pad2_keepaway\" (constraint clearance (min 1mm))\n"
      "  (condition \"B.Type == 'Pad' && B.Pad_Number == '2'\"))\n"
      "(rule \"by pin name\" (constraint clearance (min 0.3mm)) (condition \"B.Pin_Name == 'VCC'\"))\n";
  const Files f("pad_number", board_text(""), rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  route::Obstacles obs(lb.board, rules);
  for (const auto& w : obs.rules().warnings()) CHECK(w.find("does not evaluate") == std::string::npos);
  // A 0.25 mm SIG track 0.475 mm from GND's pad 2: legal by the net classes, closer than the rule.
  CHECK(obs.segment_state({2'000'000, 5'900'000}, {6'000'000, 5'900'000}, 0, 250'000, 1, false) == 2);
  CHECK(obs.fixed_code({4'000'000, 5'900'000}, 0, 125'000, 0, 1) == 2);  // cached path agrees: legal for GND only
  // A GND track 0.475 mm from SIG's pad 1: the rule does not apply.
  CHECK(obs.segment_state({2'000'000, 4'100'000}, {6'000'000, 4'100'000}, 0, 250'000, 2, false) == 0);
  CHECK(obs.fixed_code({4'000'000, 4'100'000}, 0, 125'000, 0, 2) == route::Obstacles::kFree);
  CHECK_FALSE(obs.needs_exact_routing());  // a pad's own property: the per-class cache stays valid
}

TEST_CASE("custom hole_to_hole and edge_clearance rules: the router keeps them, Net is the net code", "[rules][route]") {
  // A via (0.6 mm, drill 0.3) at (10, 4.5): its hole is 0.95 mm from the 0.8 mm hole at (10, 3), more than the 0.25 mm board minimum.
  const geom::Point p{10'000'000, 4'500'000};
  const Coord d = 600'000, drill = 300'000;
  auto obstacles_with = [&](const char* name, const std::string& dru, auto&& check) {
    const Files f(name, board_text(kHoleInTheWay), dru);
    auto lb = io::read_board_file(f.pcb.string());
    const auto rules = io::read_design_rules(f.pcb.string());
    route::Obstacles obs(lb.board, rules);
    check(obs);
  };
  auto warned = [](const route::Obstacles& obs, const std::string& text) {
    const auto& w = obs.rules().warnings();
    return std::any_of(w.begin(), w.end(), [&](const std::string& s) { return s.find(text) != std::string::npos; });
  };
  obstacles_with("h2h_none", "", [&](const route::Obstacles& obs) {
    CHECK(obs.via_state(p, d, drill, 1, 0, false) == 0);
    CHECK(obs.fixed_via_code(p, d, drill, 0, 1) != route::Obstacles::kBlocked);
  });
  obstacles_with("h2h_net", "(version 1)\n(rule \"h2h\" (constraint hole_to_hole (min 1mm)) (condition \"A.Net != B.Net\"))\n",
                 [&](const route::Obstacles& obs) {
                   CHECK(obs.rules().router_hole_to_hole() == 1'000'000);
                   CHECK(warned(obs, "rule 'h2h': the router keeps its hole to hole distance (1.000 mm)"));
                   CHECK_FALSE(warned(obs, "does not evaluate"));
                   CHECK(obs.via_state(p, d, drill, 1, 0, false) == 2);
                   CHECK(obs.fixed_via_code(p, d, drill, 0, 1) == route::Obstacles::kBlocked);  // cached path agrees
                   CHECK(obs.via_state({10'000'000, 4'600'000}, d, drill, 1, 0, false) == 0);   // 1.05 mm
                   CHECK_FALSE(obs.needs_exact_routing());
                 });
  // A 0.25 mm track 0.675 mm from the outline: legal at the board's 0.5 mm, not under a 1 mm rule for tracks.
  const geom::Point a{2'000'000, 800'000}, b{6'000'000, 800'000};
  obstacles_with("edge_zone", "(version 1)\n(rule \"zones\" (constraint edge_clearance (min 1mm)) (condition \"A.Type == 'Zone'\"))\n",
                 [&](const route::Obstacles& obs) {
                   CHECK(obs.rules().router_edge_clearance() == 500'000);  // the rule cannot hold for a track or via
                   CHECK(obs.segment_state(a, b, 0, 250'000, 1, false) == 0);
                 });
  obstacles_with("edge_track", "(version 1)\n(rule \"tracks\" (constraint edge_clearance (min 1mm)) (condition \"A.Net == 1 || A.Net == 99\"))\n",
                 [&](const route::Obstacles& obs) {
                   CHECK(obs.rules().router_edge_clearance() == 1'000'000);
                   CHECK(warned(obs, "rule 'tracks': the router keeps its edge clearance (1.000 mm)"));
                   CHECK(obs.segment_state(a, b, 0, 250'000, 1, false) == 2);
                   CHECK(obs.fixed_code({4'000'000, 800'000}, 0, 125'000, 0, 1) == route::Obstacles::kBlocked);
                 });
  // The DRC applies the hole_to_hole rule as written: between holes of different nets only.
  const std::string net_rule = "(version 1)\n(rule \"h2h\" (constraint hole_to_hole (min 1mm)) (condition \"A.Net != B.Net\"))\n";
  const Files f("h2h_drc", board_text(""), net_rule);
  auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  const drc::RuleEngine re(lb.board, rules);
  drc::CopperItem v1, v2;
  v1.kind = v2.kind = drc::ItemKind::Via;
  v1.net = 1;
  v2.net = 1;
  CHECK(re.hole_to_hole(&v1, &v2) == 250'000);
  v2.net = 2;
  CHECK(re.hole_to_hole(&v1, &v2) == 1'000'000);
}

TEST_CASE("kind tables: conditions on item types alone give the same clearances as evaluating them", "[rules][drc]") {
  // Issue #53: a condition that reads only A.Type and B.Type is evaluated once per pair of kinds. Every pair of items on the parity board
  // (pads, tracks, vias, a zone) and probes of every kind must get the same clearance, hole clearance and edge clearance either way.
  const std::string zone =
      "  (zone (net 2) (net_name \"GND\") (layer \"B.Cu\") (name \"gnd\") (hatch edge 0.5) (connect_pads (clearance 0.3))\n"
      "    (min_thickness 0.25) (fill yes (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 1 1) (xy 19 1) (xy 19 9) (xy 1 9)))\n"
      "    (filled_polygon (layer \"B.Cu\") (pts (xy 1 8) (xy 19 8) (xy 19 9) (xy 1 9))))\n";
  const std::string dru =
      "(version 1)\n"
      "(rule \"non-zone\" (condition \"A.Type != 'Zone' && B.Type != 'Zone'\") (constraint clearance (min 0.09mm)))\n"
      "(rule \"via-pad\" (condition \"A.Type == 'Via' && B.Type == 'Pad'\") (constraint clearance (min 0.3mm)))\n"
      "(rule \"track\" (layer outer) (condition \"A.Type == 'track' || B.Type == 'Arc'\") (constraint clearance (min 0.11mm)))\n"
      "(rule \"vias\" (condition \"A.Type == 'Via'\") (constraint hole_clearance (min 0.27mm)) (constraint edge_clearance (min 0.4mm)))\n"
      "(rule \"by net\" (condition \"A.NetName == 'GND' && B.Type == 'Pad'\") (constraint clearance (min 0.2mm)))\n"
      "(rule \"always\" (condition \"true\") (constraint hole_clearance (min 0.26mm)))\n";
  const Files f("kind_tables", board_text(std::string(kParityCopper) + zone), dru);
  const auto lb = io::read_board_file(f.pcb.string());
  const auto rules = io::read_design_rules(f.pcb.string());
  drc::RuleEngine table(lb.board, rules), direct(lb.board, rules);
  direct.use_kind_tables(false);
  auto items = drc::build_copper(lb.board).items;
  for (const auto kind : {drc::ItemKind::Track, drc::ItemKind::Via, drc::ItemKind::Arc, drc::ItemKind::Graphic})
    for (const model::NetId net : {0, 1, 2}) {
      drc::CopperItem probe;
      probe.kind = kind;
      probe.net = net;
      probe.index = -1;
      probe.layers = ~model::LayerMask{0};
      items.push_back(probe);
    }
  REQUIRE(std::any_of(items.begin(), items.end(), [](const drc::CopperItem& it) { return it.kind == drc::ItemKind::Zone; }));
  int differ = 0, rule_values = 0;
  for (const auto& a : items) {
    for (int layer = -1; layer < lb.board.copper_count(); ++layer) {
      differ += table.edge_clearance(a, layer) != direct.edge_clearance(a, layer);
      differ += table.hole_clearance(&a, a, layer) != direct.hole_clearance(&a, a, layer);
    }
    for (const auto& b : items)
      for (int layer = 0; layer < lb.board.copper_count(); ++layer) {
        const Coord c = table.clearance(a, b, layer);
        differ += c != direct.clearance(a, b, layer);
        differ += table.hole_clearance(&a, b, layer) != direct.hole_clearance(&a, b, layer);
        rule_values += c == 90'000 || c == 110'000 || c == 300'000;
      }
  }
  CHECK(differ == 0);
  CHECK(rule_values > 0);  // the type rules did apply somewhere
}
