// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/build_cmd.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#if !defined(_WIN32)
#  include <sys/wait.h>
#endif

#include <nlohmann/json.hpp>

#include "io/kicad/board_editor.hpp"
#include "io/kicad/board_reader.hpp"
#include "passes/silk.hpp"

namespace tmk::app {
namespace {

namespace fs = std::filesystem;

std::string q(const std::string& s) {  // quoted for the shell
#if defined(_WIN32)
  std::string r = "\"";
  for (char c : s) r += c == '"' ? std::string("\\\"") : std::string(1, c);
  return r + "\"";
#else
  std::string r = "'";
  for (char c : s) r += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return r + "'";
#endif
}

std::string mm(double v) {
  char b[32];
  std::snprintf(b, sizeof b, "%.4f", v);
  std::string s = b;
  while (s.size() > 1 && s.back() == '0') s.pop_back();
  if (s.back() == '.') s.pop_back();
  return s;
}

// Copies every file of the input's folder but boards (project, rules, schematic sheets, library tables) into `dir`, the
// project and rules renamed to `stem`, so each step's board finds its rules and KiCad's parity check its schematic.
void stage_dir(const fs::path& src_board, const fs::path& dir) {
  fs::create_directories(dir);
  for (const auto& e : fs::directory_iterator(src_board.parent_path())) {
    if (!e.is_regular_file() || e.path().extension() == ".kicad_pcb" || e.path().extension() == ".kicad_prl") continue;
    fs::copy_file(e.path(), dir / e.path().filename(), fs::copy_options::overwrite_existing);
  }
}

int run(const std::string& cmd, const fs::path& log) {
  std::printf("  $ %s\n", cmd.c_str());
  std::fflush(stdout);
#if defined(_WIN32)
  const int rc = std::system(("\"" + cmd + " > " + q(log.string()) + " 2>&1\"").c_str());
  return rc;
#else
  const int rc = std::system((cmd + " > " + q(log.string()) + " 2>&1").c_str());
  return rc == -1 ? -1 : WEXITSTATUS(rc);
#endif
}

}  // namespace

int cmd_build(const BuildOptions& o) {
  using clock = std::chrono::steady_clock;
  const auto t0 = clock::now();
  const fs::path in = fs::absolute(o.board), out = fs::absolute(o.out_dir);
  const std::string stem = in.stem().string();
  fs::create_directories(out);
  nlohmann::json summary = {{"input", in.string()}, {"steps", nlohmann::json::array()}};
  auto step = [&](const std::string& name, int rc, double s, nlohmann::json extra = {}) {
    nlohmann::json j = {{"step", name}, {"exit", rc}, {"seconds", std::round(s * 10) / 10}};
    for (auto& [k, v] : extra.items()) j[k] = v;
    summary["steps"].push_back(j);
    std::printf("%s: exit %d (%.1f s)\n", name.c_str(), rc, s);
  };
  auto since = [](clock::time_point t) { return std::chrono::duration<double>(clock::now() - t).count(); };
  auto finish = [&](int rc) {
    summary["exit"] = rc;
    summary["seconds"] = std::round(since(t0) * 10) / 10;
    std::ofstream(out / "build.json") << summary.dump(1) << "\n";
    return rc;
  };

  // ---- 1. board setup
  auto t = clock::now();
  auto lb = io::read_board_file(in.string());
  io::BoardEditor ed(lb, static_cast<std::uint64_t>(o.seed));
  auto& doc = lb.doc;
  const bool named_nets = doc.text().find("(net \"") != std::string::npos;  // KiCad 10 names nets; earlier files number them
  auto net_ref = [&](const std::string& name) -> std::string {
    for (const auto& n : lb.board.nets)
      if (n.name == name) return named_nets ? "(net " + sexpr::quote(name) + ")" : "(net " + std::to_string(n.id) + ") (net_name " + sexpr::quote(name) + ")";
    throw std::invalid_argument("build: no net named '" + name + "'");
  };
  auto rect_pts = [](double x0, double y0, double x1, double y1) {
    return "(polygon (pts (xy " + mm(x0) + " " + mm(y0) + ") (xy " + mm(x1) + " " + mm(y0) + ") (xy " + mm(x1) + " " + mm(y1) + ") (xy " + mm(x0) + " " +
           mm(y1) + ")))";
  };
  nlohmann::json setup = nlohmann::json::object();
  double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  bool have_box = false;
  if (o.outline_w > 0 && o.outline_h > 0) {
    if (!lb.board.edge_bbox().empty()) throw std::invalid_argument("build: --outline given but the board has Edge.Cuts already");
    int fi = -1;
    for (std::size_t i = 0; i < lb.board.footprints.size(); ++i)
      if (lb.board.footprints[i].reference == o.centre) fi = static_cast<int>(i);
    if (fi < 0) throw std::invalid_argument("build: --centre: no footprint '" + o.centre + "'");
    const auto& fp = lb.board.footprints[static_cast<std::size_t>(fi)];
    const double cx = static_cast<double>(fp.pos.x) / 1e6, cy = static_cast<double>(fp.pos.y) / 1e6;
    x0 = cx - o.outline_w / 2, x1 = cx + o.outline_w / 2, y0 = cy - o.outline_h / 2, y1 = cy + o.outline_h / 2;
    have_box = true;
    if (!fp.locked) {
      const sexpr::NodeId layer = doc.find(fp.node, "layer");
      if (layer != sexpr::kNoNode) doc.replace(layer, std::string(doc.raw(layer)) + " (locked yes)");
      else doc.append_child(fp.node, "(locked yes)");
    }
    doc.append_child(doc.root(), "(gr_rect (start " + mm(x0) + " " + mm(y0) + ") (end " + mm(x1) + " " + mm(y1) +
                                     ") (stroke (width 0.05) (type default)) (fill no) (layer \"Edge.Cuts\") (uuid \"" + ed.next_uuid() + "\"))");
    setup["outline"] = {{"centre", o.centre}, {"x0", x0}, {"y0", y0}, {"x1", x1}, {"y1", y1}};
  } else if (const auto bb = lb.board.edge_bbox(); !bb.empty()) {
    x0 = static_cast<double>(bb.x0) / 1e6, y0 = static_cast<double>(bb.y0) / 1e6, x1 = static_cast<double>(bb.x1) / 1e6, y1 = static_cast<double>(bb.y1) / 1e6;
    have_box = true;
  }
  if (o.keep_in_mm > 0) {
    if (!have_box) throw std::invalid_argument("build: --keep-in-mm needs an outline");
    const double k = o.keep_in_mm;
    auto keepout = [&](double a0, double b0, double a1, double b1) {
      doc.append_child(doc.root(), "(zone (layer \"F.Cu\") (uuid \"" + ed.next_uuid() +
                                       "\") (name \"keep_in\") (hatch edge 0.5) (connect_pads (clearance 0)) (min_thickness 0.25) "
                                       "(keepout (tracks allowed) (vias allowed) (pads allowed) (copperpour allowed) (footprints not_allowed)) "
                                       "(placement (enabled no) (sheetname \"\")) (fill (thermal_gap 0.5) (thermal_bridge_width 0.5) (island_removal_mode 0)) " +
                                       rect_pts(a0, b0, a1, b1) + ")");
    };
    keepout(x0, y0, x1, y0 + k);
    keepout(x0, y1 - k, x1, y1);
    keepout(x0, y0 + k, x0 + k, y1 - k);
    keepout(x1 - k, y0 + k, x1, y1 - k);
    setup["keep_in_mm"] = k;
  }
  if (!o.planes.empty()) {
    if (!have_box) throw std::invalid_argument("build: --planes needs an outline");
    nlohmann::json pl = nlohmann::json::array();
    std::size_t at = 0;
    while (at < o.planes.size()) {
      const std::size_t comma = std::min(o.planes.find(',', at), o.planes.size());
      const std::string e = o.planes.substr(at, comma - at);
      at = comma + 1;
      const auto eq = e.find('=');
      if (eq == std::string::npos) throw std::invalid_argument("build: --planes: expected LAYER=NET, got '" + e + "'");
      const std::string layer = e.substr(0, eq), net = e.substr(eq + 1);
      if (lb.board.copper_index(layer) < 0) throw std::invalid_argument("build: --planes: no copper layer '" + layer + "'");
      const double d = o.plane_inset_mm;
      std::string name = net + "_" + layer;
      for (auto& c : name) c = c == '.' ? '_' : c;
      doc.append_child(doc.root(), "(zone " + net_ref(net) + " (layer " + sexpr::quote(layer) + ") (uuid \"" + ed.next_uuid() + "\") (name " +
                                       sexpr::quote(name) + ") (hatch edge 0.5) (connect_pads yes (clearance " + mm(o.plane_clearance_mm) +
                                       ")) (min_thickness " + mm(o.plane_min_width_mm) +
                                       ") (fill (thermal_gap 0.25) (thermal_bridge_width 0.25) (island_removal_mode 0)) " +
                                       rect_pts(x0 + d, y0 + d, x1 - d, y1 - d) + ")");
      pl.push_back({{"layer", layer}, {"net", net}});
    }
    setup["planes"] = pl;
  }
  const fs::path d1 = out / "1-setup", d2 = out / "2-place", d3 = out / "3-route";
  for (const auto& d : {d1, d2, d3, out}) stage_dir(in, d);
  const fs::path b1 = d1 / (stem + ".kicad_pcb"), b2 = d2 / (stem + ".kicad_pcb"), b3 = d3 / (stem + ".kicad_pcb"), b4 = out / (stem + ".kicad_pcb");
  doc.save(b1.string());
  step("setup", 0, since(t), {{"board", b1.string()}, {"setup", setup}});

  // ---- 2. placement
#if defined(_WIN32)
  const std::string place_name = "tracemaker-place.exe";
#else
  const std::string place_name = "tracemaker-place";
#endif
  fs::path place_bin = fs::path(o.self).parent_path() / place_name;
  if (!fs::exists(place_bin)) place_bin = fs::path(o.self).parent_path().parent_path() / "place" / place_name;
  const std::string place_cmd_bin = fs::exists(place_bin) ? q(place_bin.string()) : place_name;
  std::string netlist = o.netlist;
  if (netlist.empty() && fs::exists(in.parent_path() / (stem + ".net"))) netlist = (in.parent_path() / (stem + ".net")).string();
  t = clock::now();
  std::string pc = place_cmd_bin + " " + q(b1.string()) + " -o " + q(b2.string()) + " --mode routable --scratch --route-planes --decap-hold --decap-hold-pct " + std::to_string(o.decap_hold_pct) +
                   (netlist.empty() ? "" : " --netlist " + q(netlist) + " --decap-pin-types") + (o.rf_nets.empty() ? "" : " --rf-nets " + q(o.rf_nets)) +
                   " --seed " + std::to_string(o.seed) + " --route-check " + std::to_string(o.place_route_work) + " --route-threads 8 --threads " +
                   std::to_string(o.threads) + " --loop-time " + mm(o.place_time_s) + " --json " + q((d2 / "place.json").string()) +
                   (o.place_args.empty() ? "" : " " + o.place_args);
  const int prc = run(pc, d2 / "place.log");
  step("place", prc, since(t), {{"board", b2.string()}, {"log", (d2 / "place.log").string()}});
  if (prc != 0 || !fs::exists(b2)) return finish(2);

  // ---- 3. routing
  t = clock::now();
  std::string rc_cmd = q(o.self) + " route " + q(b2.string()) + " -o " + q(b3.string()) + " --json " + q((d3 / "route.json").string()) +
                       " --soft-zones --keep-vias-off-pads --stitch-vias islands --island-repair --thermal-lanes --repair on --repair-window-mm 1,2,4,6 --repair-variants 8" +
                       " --work " + std::to_string(o.route_work) + " --time " + mm(o.route_time_s) + " --seed " + std::to_string(o.seed) +
                       " --threads " + std::to_string(o.threads) + (o.rf_nets.empty() ? "" : " --rf-nets " + q(o.rf_nets)) +
                       (o.no_tracks_on.empty() ? "" : " --no-tracks-on " + q(o.no_tracks_on)) + (o.route_args.empty() ? "" : " " + o.route_args);
  const int rrc = run(rc_cmd, d3 / "route.log");
  step("route", rrc, since(t), {{"board", b3.string()}, {"log", (d3 / "route.log").string()}});
  if (!fs::exists(b3)) return finish(2);

  // ---- 4. silkscreen
  t = clock::now();
  auto lb3 = io::read_board_file(b3.string());
  nlohmann::json silk = nlohmann::json::object();
  if (o.silk) {
    const auto sr = passes::tidy_references(lb3);
    nlohmann::json hidden = nlohmann::json::array();
    for (const auto& c : sr.changes)
      if (c.action != "moved") hidden.push_back(c.ref);
    silk = {{"checked", sr.checked}, {"moved", sr.moved}, {"hidden", sr.hidden}, {"hidden_refs", hidden}};
  }
  lb3.doc.save(b4.string());
  step("silk", 0, since(t), silk);

  // ---- 5. KiCad's DRC (with the zone refill KiCad does on save; parity against the schematic)
#if defined(_WIN32)
  const char* kicad_probe = "kicad-cli version > nul 2>&1";
#else
  const char* kicad_probe = "kicad-cli version > /dev/null 2>&1";
#endif
  if (!o.drc || std::system(kicad_probe) != 0) {
    step("drc", -1, 0, {{"skipped", o.drc ? "kicad-cli not found" : "--no-drc"}});
    return finish(rrc == 0 ? 0 : 2);
  }
  t = clock::now();
  const fs::path drc = out / "drc.json";
  const int drc_rc = run("kicad-cli pcb drc --refill-zones --save-board --severity-all --schematic-parity --format json -o " + q(drc.string()) + " " +
                             q(b4.string()),
                         out / "drc.log");
  int unconnected = -1, errors = -1, parity = -1, warnings = -1;
  try {
    std::ifstream f(drc);
    const auto j = nlohmann::json::parse(f);
    unconnected = static_cast<int>(j.value("unconnected_items", nlohmann::json::array()).size());
    parity = static_cast<int>(j.value("schematic_parity", nlohmann::json::array()).size());
    errors = warnings = 0;
    for (const auto& v : j.value("violations", nlohmann::json::array())) (v.value("severity", "") == "error" ? errors : warnings) += 1;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "build: no DRC report (%s)\n", e.what());
  }
  const bool pass = unconnected == 0 && errors == 0 && parity == 0;
  step("drc", drc_rc, since(t), {{"unconnected", unconnected}, {"errors", errors}, {"parity", parity}, {"warnings", warnings}, {"pass", pass}});
  std::printf("build: %s -> %s: %s (unconnected %d, errors %d, parity %d, warnings %d)\n", in.string().c_str(), b4.string().c_str(),
              pass ? "PASS" : "FAIL", unconnected, errors, parity, warnings);
  return finish(pass ? 0 : 2);
}

}  // namespace tmk::app
