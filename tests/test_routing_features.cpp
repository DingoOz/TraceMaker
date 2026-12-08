// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>

#include "analysis/return_path.hpp"
#include "app/route_job.hpp"
#include "core/units.hpp"
#include "drc/drc.hpp"
#include "io/kicad/board_editor.hpp"
#include "io/kicad/board_reader.hpp"
#include "passes/pin_swap.hpp"
#include "passes/widen.hpp"
#include "route/route_guide.hpp"
#include "route/router.hpp"
#include "route/xsignal.hpp"

using namespace tmk;
using Catch::Approx;

namespace {

model::DesignRules basic_rules() {
  model::DesignRules r;
  r.minimums.clearance = 150'000;
  r.minimums.track_width = 120'000;
  r.minimums.via_diameter = 600'000;
  r.minimums.through_hole_diameter = 300'000;
  r.minimums.copper_edge_clearance = 200'000;
  model::NetClass def;
  def.name = "Default";
  def.clearance = 200'000;
  def.track_width = 250'000;
  def.via_diameter = 600'000;
  def.via_drill = 300'000;
  r.classes.push_back(def);
  return r;
}

std::string write_temp_pcb(const std::string& name, const std::string& content) {
  const auto path = std::filesystem::temp_directory_path() / ("tm_feat_" + name + ".kicad_pcb");
  std::ofstream f(path);
  f << content;
  return path.string();
}

io::LoadedBoard read_board_str(const std::string& name, const std::string& content) {
  const std::string p = write_temp_pcb(name, content);
  auto lb = io::read_board_file(p);
  std::filesystem::remove(p);
  return lb;
}

}  // namespace

TEST_CASE("xSignals detect series passives and ignore decoupling caps", "[xsignals]") {
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "test")
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (net 0 "")
  (net 1 "D0")
  (net 2 "D0_R")
  (net 3 "D1")
  (net 4 "D1_R")
  (net 5 "GND")
  (net 6 "+3V3")
  (gr_rect (start 0 0) (end 40 30) (stroke (width 0.1)) (layer "Edge.Cuts"))
  (footprint "IC" (layer "F.Cu") (at 5 10)
    (property "Reference" "U1")
    (pad "1" smd rect (at 0 0) (size 0.8 0.8) (layers "F.Cu") (net 1 "D0"))
    (pad "2" smd rect (at 0 4) (size 0.8 0.8) (layers "F.Cu") (net 3 "D1"))
    (pad "3" smd rect (at 0 8) (size 0.8 0.8) (layers "F.Cu") (net 6 "+3V3"))
  )
  (footprint "R_0603" (layer "F.Cu") (at 15 10)
    (property "Reference" "R1")
    (pad "1" smd rect (at -0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 1 "D0"))
    (pad "2" smd rect (at 0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 2 "D0_R"))
  )
  (footprint "R_0603" (layer "F.Cu") (at 15 14)
    (property "Reference" "R2")
    (pad "1" smd rect (at -0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 3 "D1"))
    (pad "2" smd rect (at 0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 4 "D1_R"))
  )
  (footprint "C_0603" (layer "F.Cu") (at 10 18)
    (property "Reference" "C1")
    (pad "1" smd rect (at -0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 6 "+3V3"))
    (pad "2" smd rect (at 0.8 0) (size 0.8 0.8) (layers "F.Cu") (net 5 "GND"))
  )
  (footprint "IC" (layer "F.Cu") (at 25 10)
    (property "Reference" "U2")
    (pad "1" smd rect (at 0 0) (size 0.8 0.8) (layers "F.Cu") (net 2 "D0_R"))
    (pad "2" smd rect (at 10 12) (size 0.8 0.8) (layers "F.Cu") (net 4 "D1_R"))
  )
))";

  const auto lb = read_board_str("xs", pcb);
  const auto& b = lb.board;

  // R1 and R2 are series passives; C1 (+3V3 to GND) is a decoupling cap and must NOT be a series passive.
  CHECK(route::is_series_passive(b, 1));   // R1
  CHECK(route::is_series_passive(b, 2));   // R2
  CHECK(!route::is_series_passive(b, 3));  // C1 (+3V3 -> GND)

  const auto xs = route::detect_xsignals(b);
  REQUIRE(xs.size() == 2);
  CHECK(xs[0].nets.size() == 2);
  CHECK(xs[0].passives.size() == 1);
  CHECK(xs[1].nets.size() == 2);
  CHECK(xs[1].passives.size() == 1);

  // Expanding D0 across series passives finds D0_R.
  const auto extra = route::expand_nets_across_passives(b, {b.net_by_name("D0")});
  REQUIRE(extra.size() == 1);
  CHECK(extra[0] == b.net_by_name("D0_R"));

  // End-to-end xSignal skew tuning: D0->R1->D0_R is much shorter than D1->R2->D1_R; tuning meanders D0/D0_R.
  const auto rules = basic_rules();
  route::RouterOptions opt;
  opt.work_budget = 500'000;
  opt.xsignal_groups.push_back(route::xsignal_group_from_option(b, "DATA=D[0-1]", mm_to_nm(2.0)));
  REQUIRE(opt.xsignal_groups[0].members.size() == 2);

  route::Router router(b, rules, opt);
  const auto res = router.run();
  REQUIRE(res.routed == res.connections);

  model::Board routed = b;
  routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
  routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
  const auto joined = route::nets_joined(routed, rules);
  const auto vh = drc::via_heights(routed, rules);
  const auto st = route::measure_xsignal_group(routed, vh, routed.tracks, routed.arcs, routed.vias, joined, opt.xsignal_groups[0]);
  CHECK(st.routed == 2);
  CHECK(st.skew() <= static_cast<double>(mm_to_nm(2.0)) + 1e-3);
  CHECK(st.within_limit());

  // Return-path audit with follow_xsignals=true expands D0 to include D0_R automatically.
  analysis::ReturnPathOptions rpo;
  rpo.name_patterns = {"D0"};
  rpo.follow_xsignals = true;
  const auto rpr = analysis::analyse_return_paths(routed, rules, rpo);
  CHECK(rpr.nets.size() == 2);
}

TEST_CASE("Corridor route guides from KiCad User.Drawings steer routing", "[route-guides]") {
  // SIG0 pads are at (5, 20) and (35, 20), so the straight path is along y = 20.
  // A hard route guide on User.Drawings routes a corridor north through y = 6.
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "test")
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (40 "User.Drawings" user) (41 "User.Eco1" user) (44 "Edge.Cuts" user))
  (net 0 "")
  (net 1 "SIG0")
  (gr_rect (start 0 0) (end 40 30) (stroke (width 0.1)) (layer "Edge.Cuts"))
  (gr_line (start 5 20) (end 5 6) (stroke (width 0.2)) (layer "User.Drawings"))
  (gr_line (start 5 6) (end 35 6) (stroke (width 0.2)) (layer "User.Drawings"))
  (gr_line (start 35 6) (end 35 20) (stroke (width 0.2)) (layer "User.Drawings"))
  (gr_text "guide:SIG*:width=4mm:hard:layer=F.Cu" (at 20 6) (layer "User.Drawings"))
  (gr_rect (start 10 22) (end 30 28) (stroke (width 0.2)) (layer "User.Eco1"))
  (gr_text "guide:SIG*" (at 20 25) (layer "User.Eco1"))
  (footprint "P" (layer "F.Cu") (at 5 20)
    (property "Reference" "J1")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "SIG0"))
  )
  (footprint "P" (layer "F.Cu") (at 35 20)
    (property "Reference" "J2")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "SIG0"))
  )
))";

  const auto lb = read_board_str("xs", pcb);
  const auto& b = lb.board;
  const auto rules = basic_rules();

  std::vector<std::string> notes;
  const auto guides = route::parse_board_route_guides(b, rules, {}, &notes);
  REQUIRE(guides.size() == 2);
  CHECK(guides[0].hard);
  CHECK(guides[0].segments.size() == 3);
  CHECK(guides[0].radius == mm_to_nm(2.0));
  CHECK(guides[0].layers == model::layer_bit(0));
  CHECK(guides[1].polygons.size() == 1);
  CHECK(!guides[1].hard);

  // Route using only the first (north detour) hard guide.
  route::RouterOptions opt;
  opt.work_budget = 500'000;
  opt.route_guides.push_back(guides[0]);
  route::Router router(b, rules, opt);
  const auto res = router.run();
  REQUIRE(res.routed == 1);
  CHECK(res.route_guides_matched == 1);
  REQUIRE(!res.tracks.empty());

  // Verify the route actually went north into the corridor (min Y <= 9 mm) and stayed on F.Cu.
  Coord min_y = INT64_MAX;
  for (const auto& t : res.tracks) {
    CHECK(t.layer == 0);
    min_y = std::min({min_y, t.a.y, t.b.y});
  }
  CHECK(min_y <= mm_to_nm(9.0));

  // Verify CLI spec parser as well.
  const auto cli_g = route::parse_route_guide_spec(b, rules, {}, "SIG*:5,20;20,6;35,20:width=3mm:hard:layer=F.Cu");
  CHECK(cli_g.hard);
  CHECK(cli_g.segments.size() == 2);
  CHECK(cli_g.radius == mm_to_nm(1.5));
  CHECK(cli_g.nets.size() == 1);
}

TEST_CASE("Pin swapping untangles crossed ratsnest and persists via BoardEditor", "[pin-swap]") {
  // U1 pads at (5, 5) and (5, 15); U2 pads at (25, 5) and (25, 15).
  // Crossed nets: U1.1 -> U2.2 (NET_A), U1.2 -> U2.1 (NET_B).
  // Plus a crossed non-polarized resistor R1 whose pins can auto-swap.
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "test")
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (net 0 "")
  (net 1 "NET_A")
  (net 2 "NET_B")
  (gr_rect (start 0 0) (end 30 20) (stroke (width 0.1)) (layer "Edge.Cuts"))
  (footprint "IC" (layer "F.Cu") (at 5 10)
    (property "Reference" "U1")
    (pad "1" smd rect (at 0 -5) (size 1 1) (layers "F.Cu") (net 1 "NET_A"))
    (pad "2" smd rect (at 0 5) (size 1 1) (layers "F.Cu") (net 2 "NET_B"))
  )
  (footprint "IC" (layer "F.Cu") (at 25 10)
    (property "Reference" "U2")
    (pad "1" smd rect (at 0 -5) (size 1 1) (layers "F.Cu") (net 2 "NET_B"))
    (pad "2" smd rect (at 0 5) (size 1 1) (layers "F.Cu") (net 1 "NET_A"))
  )
))";

  auto lb = read_board_str("ps", pcb);
  passes::PinSwapOptions pso;
  pso.groups.push_back(passes::parse_swap_group_spec("U1:1,2"));
  const auto res = passes::optimize_pin_swaps(lb.board, pso);

  CHECK(res.crossings_before == 1);
  CHECK(res.crossings_after == 0);
  CHECK(res.wirelength_after_mm < res.wirelength_before_mm);
  REQUIRE(res.swaps.size() == 1);
  REQUIRE(res.pad_updates.size() == 2);

  // Persist swaps into the s-expression document and re-read to verify lossless KiCad output.
  io::BoardEditor ed(lb, 1);
  for (const auto& [pi, net] : res.pad_updates) ed.set_pad_net(static_cast<std::size_t>(pi), net);
  const auto reread = read_board_str("ps_out", ed.write());
  CHECK(reread.board.pads[0].net == reread.board.net_by_name("NET_B"));
  CHECK(reread.board.pads[1].net == reread.board.net_by_name("NET_A"));
}

TEST_CASE("Neck-down max-length splits long narrowed tracks and flags violations", "[neck-down]") {
  // Single unobstructed 10 mm track narrowed to 0.12 mm on a net whose class width is 0.25 mm.
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "test")
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (net 0 "")
  (net 1 "SIG")
  (net 2 "BLK")
  (gr_rect (start 0 0) (end 30 20) (stroke (width 0.1)) (layer "Edge.Cuts"))
  (footprint "P" (layer "F.Cu") (at 5 10)
    (property "Reference" "J1")
    (pad "1" smd rect (at 0 0) (size 0.14 0.4) (layers "F.Cu") (net 1 "SIG"))
  )
  (footprint "P" (layer "F.Cu") (at 15 10)
    (property "Reference" "J2")
    (pad "1" smd rect (at 0 0) (size 0.14 0.4) (layers "F.Cu") (net 1 "SIG"))
  )
))";

  const auto lb = read_board_str("xs", pcb);
  const auto rules = basic_rules();

  // Case 1: unobstructed middle body -> split at 2 mm from each end, middle 6 mm widens to 0.25 mm, 0 violations.
  {
    std::vector<model::Track> tracks = {
        model::Track{geom::Point{mm_to_nm(5), mm_to_nm(10)}, geom::Point{mm_to_nm(15), mm_to_nm(10)}, mm_to_nm(0.12), 0, 1}};
    passes::WidenOptions wo;
    wo.max_neck_length = mm_to_nm(2.0);
    const auto wr = passes::widen_tracks(lb.board, rules, tracks, {}, wo);
    CHECK(wr.neck_splits == 1);
    REQUIRE(tracks.size() == 3);
    CHECK(tracks[1].width == mm_to_nm(0.25));  // middle 6 mm widened to full class width
    CHECK(wr.neck_violations.empty());
  }

  // Case 2: parallel obstacle track pinches the entire run so it cannot widen -> flags a NeckViolation (> 2 mm).
  {
    model::Board pinched = lb.board;
    // Place a BLK track 0.36 mm above SIG: leaves clearance for 0.12 mm width (0.06 + 0.06 + 0.20 = 0.32 <= 0.36),
    // but blocks widening to 0.25 mm (0.125 + 0.06 + 0.20 = 0.385 > 0.36).
    pinched.tracks.push_back(
        model::Track{geom::Point{mm_to_nm(5), mm_to_nm(9.64)}, geom::Point{mm_to_nm(15), mm_to_nm(9.64)}, mm_to_nm(0.12), 0, 2});
    std::vector<model::Track> tracks = {
        model::Track{geom::Point{mm_to_nm(5), mm_to_nm(10)}, geom::Point{mm_to_nm(15), mm_to_nm(10)}, mm_to_nm(0.12), 0, 1}};
    passes::WidenOptions wo;
    wo.max_neck_length = mm_to_nm(2.0);
    const auto wr = passes::widen_tracks(pinched, rules, tracks, {}, wo);
    REQUIRE(wr.neck_violations.size() == 1);
    CHECK(wr.neck_violations[0].net == 1);
    CHECK(wr.neck_violations[0].necked_length > mm_to_nm(2.0));
  }
}

TEST_CASE("RouteJob integrates pin swap, route guides, xsignals, and max-neck-mm end-to-end", "[routing-features-job]") {
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "test")
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (40 "User.Drawings" user) (44 "Edge.Cuts" user))
  (net 0 "")
  (net 1 "A")
  (net 2 "B")
  (gr_rect (start 0 0) (end 30 20) (stroke (width 0.1)) (layer "Edge.Cuts"))
  (gr_line (start 5 5) (end 25 5) (stroke (width 0.2)) (layer "User.Drawings"))
  (gr_text "guide:B:width=3mm" (at 15 5) (layer "User.Drawings"))
  (footprint "IC" (layer "F.Cu") (at 5 10)
    (property "Reference" "U1")
    (pad "1" smd rect (at 0 -5) (size 1 1) (layers "F.Cu") (net 1 "A"))
    (pad "2" smd rect (at 0 5) (size 1 1) (layers "F.Cu") (net 2 "B"))
  )
  (footprint "IC" (layer "F.Cu") (at 25 10)
    (property "Reference" "U2")
    (pad "1" smd rect (at 0 -5) (size 1 1) (layers "F.Cu") (net 2 "B"))
    (pad "2" smd rect (at 0 5) (size 1 1) (layers "F.Cu") (net 1 "A"))
  )
))";

  const std::string in_path = write_temp_pcb("job_in", pcb);
  const std::string out_path = (std::filesystem::temp_directory_path() / "tm_feat_job_out.kicad_pcb").string();

  app::RouteJob job;
  job.in = in_path;
  job.out = out_path;
  job.variants = 1;
  job.opt.work_budget = 300'000;
  job.swap_pins = {"U1:1,2"};
  job.route_guides = true;
  job.max_neck_mm = 2.0;

  const auto res = app::run_route_job(job);
  CHECK(res.exit_code() == 0);
  REQUIRE(res.summary.contains("pin_swaps"));
  CHECK(res.summary["pin_swaps"]["crossings_before"] == 1);
  CHECK(res.summary["pin_swaps"]["crossings_after"] == 0);
  REQUIRE(res.summary.contains("route_guides"));
  CHECK(res.summary["route_guides"]["connections_matched"] == 1);
  REQUIRE(res.summary.contains("widen"));
  CHECK(res.summary["widen"]["max_neck_mm"] == Approx(2.0));

  std::filesystem::remove(in_path);
  std::filesystem::remove(out_path);
}
