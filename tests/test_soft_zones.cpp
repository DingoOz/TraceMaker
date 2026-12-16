// SPDX-License-Identifier: GPL-3.0-or-later
// Plane targets with --soft-zones (doc 05 §26): teardrops are no planes, and a plane no pad of the net can reach is
// no target.
#include <catch2/catch_test_macros.hpp>

#include "core/platform.hpp"

#include <filesystem>
#include <fstream>
#include <string>

#include "app/route_job.hpp"
#include "drc/drc.hpp"
#include "io/kicad/board_reader.hpp"
#include "io/kicad/project_reader.hpp"
#include "route/router.hpp"

using namespace tmk;
namespace fs = std::filesystem;

namespace {

// 30 x 20 mm, four copper layers. Net S joins two F.Cu pads 20 mm apart; `extra` adds copper of S.
std::string board_text(const std::string& extra) {
  return R"((kicad_pcb (version 20240108) (generator "pcbnew")
  (general (thickness 1.6))
  (layers (0 "F.Cu" signal) (1 "In1.Cu" signal) (2 "In2.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (setup (pad_to_mask_clearance 0))
  (net 0 "") (net 1 "S")
  (footprint "T:P" (layer "F.Cu") (at 5 10) (property "Reference" "R1")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "S")))
  (footprint "T:P" (layer "F.Cu") (at 25 10) (property "Reference" "R2")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "S")))
  (gr_rect (start 0 0) (end 30 20) (stroke (width 0.1) (type default)) (fill none) (layer "Edge.Cuts"))
)" + extra + ")\n";
}

std::string zone(const std::string& layer, const std::string& pts, bool teardrop) {
  return "  (zone (net 1) (net_name \"S\") (layer \"" + layer + "\") (hatch edge 0.5) (connect_pads (clearance 0.2))" +
         (teardrop ? " (attr (teardrop (type padvia)))" : "") +
         " (min_thickness 0.25)\n    (fill yes (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts " + pts +
         "))\n    (filled_polygon (layer \"" + layer + "\") (pts " + pts + ")))\n";
}

// An isolated 4 mm^2 teardrop of S between the pads (left behind by deleted routing), and a plane of S on In1.Cu.
const std::string kTeardrop = zone("F.Cu", "(xy 14 3) (xy 16 3) (xy 16 5) (xy 14 5)", true);
const std::string kPlane = zone("In1.Cu", "(xy 2 2) (xy 28 2) (xy 28 18) (xy 2 18)", false);

struct Files {
  fs::path dir, pcb;
  Files(const std::string& name, const std::string& board, const std::string& dru) {
    dir = fs::temp_directory_path() / ("tmk_soft_zones_" + name + "_" + std::to_string(tmk::platform::current_pid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    pcb = dir / "b.kicad_pcb";
    std::ofstream(pcb) << board;
    if (!dru.empty()) std::ofstream(dir / "b.kicad_dru") << dru;
  }
  ~Files() { fs::remove_all(dir); }
};

route::RouteResult run(const Files& f, bool soft, bool vias = true) {
  const auto lb = io::read_board_file(f.pcb.string());
  route::RouterOptions o;
  o.work_budget = 3'000'000;
  o.time_limit_s = 600;
  o.gpu_device = -1;
  o.soft_zones = soft;
  o.allow_vias = vias;
  return route::Router(lb.board, io::read_design_rules(f.pcb.string()), o).run();
}

}  // namespace

TEST_CASE("soft zones: a teardrop is read as one and is never a plane target", "[route][planes]") {
  const Files f("teardrop", board_text(kTeardrop + kPlane), "");
  const auto b = io::read_board_file(f.pcb.string()).board;
  REQUIRE(b.zones.size() == 2);
  CHECK(b.zones[0].teardrop);
  CHECK_FALSE(b.zones[1].teardrop);

  // Teardrop alone: one pad-to-pad connection, not two connections into the teardrop.
  const Files t("teardrop_only", board_text(kTeardrop), "");
  const auto r = run(t, true);
  CHECK(r.connections == 1);
  CHECK(r.routed == 1);
}

TEST_CASE("soft zones: a plane no pad of the net can reach is no target", "[route][planes]") {
  // Reachable: both pads drop a via into the plane.
  const Files f("plane", board_text(kPlane), "");
  const auto reach = run(f, true);
  CHECK(reach.connections == 2);
  CHECK(reach.routed == 2);
  CHECK(!reach.vias.empty());

  // Without vias the F.Cu pads cannot reach In1.Cu: the pads join each other instead of two dead plane connections.
  const auto novias = run(f, true, false);
  CHECK(novias.connections == 1);
  CHECK(novias.routed == 1);
  CHECK(novias.vias.empty());

  // The same when a custom rule forbids S's vias.
  const Files g("plane_rule", board_text(kPlane), "(version 1)\n(rule \"no S vias\" (condition \"A.NetName == 'S'\") (constraint disallow via))\n");
  const auto rule = run(g, true);
  CHECK(rule.connections == 1);
  CHECK(rule.routed == 1);
  CHECK(rule.vias.empty());
}

TEST_CASE("soft zones: one through via joins every same-net plane it passes through", "[route][planes]") {
  // S planes on In1.Cu and In2.Cu, joined by nothing: two plane targets besides the two pads. A via from a pad
  // passes through both planes, so the second plane needs no connection of its own.
  const Files f("two_planes", board_text(kPlane + zone("In2.Cu", "(xy 2 2) (xy 28 2) (xy 28 18) (xy 2 18)", false)), "");
  const auto r = run(f, true);
  CHECK(r.connections == 3);
  CHECK(r.routed == 3);
  CHECK(r.vias.size() == 2);
}

TEST_CASE("saved zone fills: routed softly and refilled by default, fixed with --no-fill-planes (issue #98)", "[route][planes]") {
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "pcbnew")
  (general (thickness 1.6))
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (setup (pad_to_mask_clearance 0))
  (net 0 "") (net 1 "GND") (net 2 "S0") (net 3 "S1") (net 4 "S2")
  (gr_rect (start 0 0) (end 30 24) (stroke (width 0.1) (type solid)) (fill none) (layer "Edge.Cuts"))
  (footprint "T:P" (layer "F.Cu") (at 4 6) (property "Reference" "A0") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 2 "S0")))
  (footprint "T:P" (layer "F.Cu") (at 26 6) (property "Reference" "B0") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 2 "S0")))
  (footprint "T:P" (layer "F.Cu") (at 4 12) (property "Reference" "A1") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 3 "S1")))
  (footprint "T:P" (layer "F.Cu") (at 26 12) (property "Reference" "B1") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 3 "S1")))
  (footprint "T:P" (layer "F.Cu") (at 4 18) (property "Reference" "A2") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 4 "S2")))
  (footprint "T:P" (layer "F.Cu") (at 26 18) (property "Reference" "B2") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 4 "S2")))
  (footprint "T:P" (layer "F.Cu") (at 15 3) (property "Reference" "G1") (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "GND")))
  (zone (net 1) (net_name "GND") (layer "F.Cu") (name "GND F.Cu") (hatch edge 0.5) (connect_pads yes (clearance 0.3))
    (min_thickness 0.2) (fill yes (thermal_gap 0.5) (thermal_bridge_width 0.5))
    (polygon (pts (xy 0.5 0.5) (xy 29.5 0.5) (xy 29.5 23.5) (xy 0.5 23.5)))
    (filled_polygon (layer "F.Cu") (pts (xy 0.5 0.5) (xy 29.5 0.5) (xy 29.5 23.5) (xy 0.5 23.5))))
  (zone (net 1) (net_name "GND") (layer "B.Cu") (name "GND B.Cu") (hatch edge 0.5) (connect_pads yes (clearance 0.3))
    (min_thickness 0.2) (fill yes (thermal_gap 0.5) (thermal_bridge_width 0.5))
    (polygon (pts (xy 0.5 0.5) (xy 29.5 0.5) (xy 29.5 23.5) (xy 0.5 23.5)))
    (filled_polygon (layer "B.Cu") (pts (xy 0.5 0.5) (xy 29.5 0.5) (xy 29.5 23.5) (xy 0.5 23.5))))
)
)";
  const Files f("saved_fills_98", pcb, "");
  app::RouteJob job;
  job.in = f.pcb.string();
  job.out = (f.dir / "out.kicad_pcb").string();
  job.opt.work_budget = 1'000'000;
  job.opt.gpu_device = -1;
  job.variants = 1;
  job.threads = 1;
  job.fill_planes = true;
  const auto res = app::run_route_job(job);
  CHECK(res.exit_code() == 0);
  CHECK(res.result.routed == res.result.connections);
  CHECK(res.result.routed == 4);
  CHECK(res.unconnected_after_refill == 0);
  const auto out_lb = io::read_board_file(job.out);
  const auto drc_rep = drc::run_drc(out_lb.board, io::read_design_rules(job.out));
  CHECK(drc_rep.violations.empty());
  CHECK(drc_rep.unconnected.empty());

  // With --no-fill-planes (fill_planes = false), saved fills stay fixed copper and a warning is logged.
  app::RouteJob fixed_job = job;
  fixed_job.out = (f.dir / "fixed.kicad_pcb").string();
  fixed_job.fill_planes = false;
  bool warned = false;
  fixed_job.log = [&](const std::string& l) {
    if (l.find("has a saved fill") != std::string::npos) warned = true;
  };
  const auto fres = app::run_route_job(fixed_job);
  CHECK(fres.result.routed == 0);
  CHECK(warned);
}

TEST_CASE("pre-routed island copper: vias and alternate pads serve as route starts and targets (issue #97)", "[route]") {
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "pcbnew")
  (general (thickness 1.6))
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (setup (pad_to_mask_clearance 0))
  (net 0 "") (net 1 "SIG1") (net 2 "SIG2")
  (gr_rect (start 0 0) (end 30 24) (stroke (width 0.1) (type solid)) (fill none) (layer "Edge.Cuts"))
  (footprint "T:P" (layer "F.Cu") (at 4 6) (property "Reference" "U1")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "SIG1")))
  (footprint "T:P" (layer "F.Cu") (at 26 6) (property "Reference" "U2")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "SIG1")))
  (segment (start 4 6) (end 6 6) (width 0.25) (layer "F.Cu") (net 1) (locked yes))
  (via (at 6 6) (size 0.6) (drill 0.3) (layers "F.Cu" "B.Cu") (net 1) (locked yes))
  (zone (net 0) (net_name "") (layer "F.Cu") (name "only the via") (hatch edge 0.5) (connect_pads (clearance 0))
    (min_thickness 0.25) (keepout (tracks not_allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))
    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 2 4) (xy 8 4) (xy 8 8) (xy 2 8))))
  (footprint "T:P" (layer "F.Cu") (at 18 18) (property "Reference" "U3")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 2 "SIG2")))
  (footprint "T:P" (layer "F.Cu") (at 4 20) (property "Reference" "U4")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 2 "SIG2")))
  (footprint "T:P" (layer "F.Cu") (at 26 18) (property "Reference" "U5")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 2 "SIG2")))
  (segment (start 18 18) (end 18 16) (width 0.25) (layer "F.Cu") (net 2) (locked yes))
  (via (at 18 16) (size 0.6) (drill 0.3) (layers "F.Cu" "B.Cu") (net 2) (locked yes))
  (segment (start 18 16) (end 4 16) (width 0.25) (layer "B.Cu") (net 2) (locked yes))
  (segment (start 4 16) (end 4 18) (width 0.25) (layer "B.Cu") (net 2) (locked yes))
  (via (at 4 18) (size 0.6) (drill 0.3) (layers "F.Cu" "B.Cu") (net 2) (locked yes))
  (segment (start 4 18) (end 4 20) (width 0.25) (layer "F.Cu") (net 2) (locked yes))
  (zone (net 0) (net_name "") (layer "F.Cu") (name "U3 enclosed") (hatch edge 0.5) (connect_pads (clearance 0))
    (min_thickness 0.25) (keepout (tracks not_allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints allowed))
    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 16 14) (xy 20 14) (xy 20 20) (xy 16 20))))
)
)";
  const Files f("island_starts_97", pcb, "");
  const auto lb = io::read_board_file(f.pcb.string());
  route::RouterOptions o;
  o.work_budget = 1'000'000;
  o.time_limit_s = 600;
  o.gpu_device = -1;
  o.vias_off_pads = true;
  const auto r = route::Router(lb.board, io::read_design_rules(f.pcb.string()), o).run();
  CHECK(r.connections == 2);
  CHECK(r.routed == 2);
  model::Board routed = lb.board;
  routed.tracks.insert(routed.tracks.end(), r.tracks.begin(), r.tracks.end());
  routed.vias.insert(routed.vias.end(), r.vias.begin(), r.vias.end());
  const auto drc_rep = drc::run_drc(routed, io::read_design_rules(f.pcb.string()));
  CHECK(drc_rep.unconnected.empty());
  for (const auto& v : drc_rep.violations) CHECK(v.type == "items_not_allowed");  // only the pre-existing locked stubs in the keepout
}

TEST_CASE("D202: --pour-after: pads in a pour on that layer reach the plane below by a via, the zones stay", "[soft-zones][route][m28]") {
  // Two GND pads on F.Cu under a GND pour on F.Cu, and a GND plane on B.Cu; neither zone has a fill (filled in memory).
  const std::string pcb = R"((kicad_pcb (version 20240108) (generator "pcbnew")
  (general (thickness 1.6))
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (44 "Edge.Cuts" user))
  (setup (pad_to_mask_clearance 0))
  (net 0 "") (net 1 "GND")
  (footprint "T:P" (layer "F.Cu") (at 5 10) (property "Reference" "R1")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "GND") (zone_connect 2)))
  (footprint "T:P" (layer "F.Cu") (at 25 10) (property "Reference" "R2")
    (pad "1" smd rect (at 0 0) (size 1 1) (layers "F.Cu") (net 1 "GND") (zone_connect 2)))
  (gr_rect (start 0 0) (end 30 20) (stroke (width 0.1) (type default)) (fill none) (layer "Edge.Cuts"))
  (zone (net 1) (net_name "GND") (layer "F.Cu") (hatch edge 0.5) (connect_pads yes (clearance 0.2)) (min_thickness 0.25)
    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 1 1) (xy 29 1) (xy 29 19) (xy 1 19))))
  (zone (net 1) (net_name "GND") (layer "B.Cu") (hatch edge 0.5) (connect_pads yes (clearance 0.2)) (min_thickness 0.25)
    (fill (thermal_gap 0.5) (thermal_bridge_width 0.5)) (polygon (pts (xy 1 1) (xy 29 1) (xy 29 19) (xy 1 19))))
)
)";
  const Files f("pour_after", pcb, "");
  app::RouteJob job;
  job.in = f.pcb.string();
  job.opt.work_budget = 1'000'000;
  job.opt.gpu_device = -1;
  job.variants = 1;
  job.threads = 1;
  job.opt.soft_zones = true;
  auto vias_of = [&](const std::string& out, const std::string& pour_after) {
    app::RouteJob j = job;
    j.out = (f.dir / out).string();
    j.pour_after = pour_after;
    const auto res = app::run_route_job(j);
    CHECK(res.exit_code() == 0);
    const auto lb = io::read_board_file(j.out);
    CHECK(lb.board.zones.size() == 2);  // the board keeps both pours
    int gnd = 0;
    for (const auto& v : lb.board.vias) gnd += v.net == 1;
    return gnd;
  };
  // Without it the F.Cu pour joins the two pads, and one via ties the pour to the B.Cu plane.
  const int plain = vias_of("plain.kicad_pcb", "");
  // With it the routing pass does not see the F.Cu fill: each pad drops its own via into the B.Cu plane.
  const int after = vias_of("after.kicad_pcb", "F.Cu");
  INFO("plain " << plain << ", pour-after " << after);
  CHECK(plain == 1);
  CHECK(after == 2);
  // A layer that does not exist is an error.
  app::RouteJob bad = job;
  bad.out = (f.dir / "bad.kicad_pcb").string();
  bad.pour_after = "In7.Cu";
  CHECK_THROWS(app::run_route_job(bad));
}
