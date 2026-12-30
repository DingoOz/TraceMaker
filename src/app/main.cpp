// SPDX-License-Identifier: GPL-3.0-or-later
// tracemaker: command-line front end. Subcommands grow with the roadmap (route, place, bench, serve, replay).
#include <CLI/CLI.hpp>
#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif
#include "core/platform.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>

#include "app/causes.hpp"
#include "app/chains.hpp"
#include "drc/fit_rules.hpp"
#include "app/defects.hpp"
#include "app/inspect.hpp"
#include "advice/advice.hpp"
#include "analysis/escape_proof.hpp"
#include "analysis/layout_rules.hpp"
#include "analysis/return_path.hpp"
#include "app/route_job.hpp"
#include "app/tui.hpp"
#include "app/tui_jobs.hpp"
#include "core/live.hpp"
#include "core/rng.hpp"
#include "crules/engine.hpp"
#include "crules/parts.hpp"
#include "drc/drc.hpp"
#include "drc/fab_presets.hpp"
#include "drc/refill.hpp"
#include "io/kicad/project_reader.hpp"
#include "io/kicad/sch_backannotate.hpp"
#include "io/srj/srj.hpp"
#include "route/layer_limits.hpp"
#include "route/router.hpp"
#include "session/daemon.hpp"
#include "session/session.hpp"
#include "session/transport.hpp"
#include "server/messages.hpp"
#include "server/viewer_server.hpp"
#include "learn/knowledge_base.hpp"
#include "passes/silk.hpp"
#include "app/build_cmd.hpp"
#include "passes/style.hpp"
#include "route/cut_test.hpp"
#include "route/diff_pair.hpp"
#include "route/escape.hpp"
#include "route/escape_flow.hpp"
#include "route/obstacles.hpp"
#include "core/version.hpp"
#include "report/render.hpp"
#include "gpu/device.hpp"
#include "io/kicad/board_editor.hpp"
#include "io/kicad/board_reader.hpp"

namespace {

int cmd_gpu_info() {
  const auto backend = tmk::gpu::compiled_backend();
  if (backend == tmk::gpu::Backend::Cpu) {
    std::puts("This build has no GPU support (cpu-only). CPU reference paths are used.");
    return 0;
  }
  const auto devices = tmk::gpu::list_devices();
  if (devices.empty()) {
    std::puts("No GPU devices visible. CPU reference paths will be used.");
    return 0;
  }
  constexpr double kMiB = 1024.0 * 1024.0;
  for (const auto& d : devices) {
    if (backend == tmk::gpu::Backend::Cuda) {
      std::printf("cuda:%d  %-24s sm_%d%d  free %7.0f / %7.0f MiB  %s\n", d.index, d.name.c_str(), d.cc_major,
                  d.cc_minor, static_cast<double>(d.free_bytes) / kMiB, static_cast<double>(d.total_bytes) / kMiB,
                  d.uuid.c_str());
    } else {
      std::printf("metal:%d  %-24s working-set headroom %7.0f / %7.0f MiB  %s\n", d.index, d.name.c_str(),
                  static_cast<double>(d.free_bytes) / kMiB, static_cast<double>(d.total_bytes) / kMiB, d.uuid.c_str());
    }
  }
  return 0;
}

// Style metric of every track, arc and via of a board (doc 05 §39.2), whoever routed it.
int cmd_style(const std::string& path, const std::string& json_path, bool connections) {
  const auto lb = tmk::io::read_board_file(path);
  const auto& b = lb.board;
  const auto rep = tmk::passes::measure_style(b, b.tracks, b.arcs, b.vias);
  const auto j = tmk::passes::style_json(b, rep, connections);
  std::printf("%zu connections, %d segments, %.2f mm, %d vias\n", rep.connections.size(), rep.segments, tmk::nm_to_mm(rep.length), rep.vias);
  std::printf("bends %d (%.2f per connection), acute angles %d, stair-steps %d, short segments %d, off-angle segments %d, arcs %d\n", rep.bends,
              rep.bends_per_connection(), rep.acute, rep.stair_steps, rep.short_segments, rep.off_angle, rep.arcs);
  std::printf("detour ratio %.3f, long detours %d\n", rep.detour_ratio(), rep.long_detours);
  if (!json_path.empty()) std::ofstream(json_path) << j.dump(1) << "\n";
  return 0;
}

// Applies a fixed set of edits (used by tests/integration to check edited files against KiCad):
// moves and rotates the first two unlocked footprints, removes the first track and via, adds a track and a via.
int cmd_selftest_edit(const std::string& in, const std::string& out) {
  auto lb = tmk::io::read_board_file(in);
  tmk::io::BoardEditor ed(lb, 7);
  auto& b = lb.board;
  int moved = 0;
  for (std::size_t i = 0; i < b.footprints.size() && moved < 2; ++i) {
    const auto& f = b.footprints[i];
    if (f.locked) continue;
    ed.move_footprint(i, {f.pos.x + 1'270'000, f.pos.y - 635'000}, f.angle + (moved == 0 ? 90.0 : 45.0));
    ++moved;
  }
  if (!b.tracks.empty()) ed.remove_track(0);
  if (!b.vias.empty()) ed.remove_via(0);
  const tmk::model::NetId net = b.nets.size() > 1 ? 1 : 0;
  ed.add_track({{10'000'000, 10'000'000}, {12'500'000, 12'500'000}, 250'000, 0, net, false, tmk::sexpr::kNoNode});
  ed.add_via({{12'500'000, 12'500'000}, 600'000, 300'000, 0, b.copper_count() - 1, tmk::model::ViaType::Through, net,
              false, tmk::sexpr::kNoNode});
  ed.save(out);
  std::printf("edited %s -> %s (%d footprints moved)\n", in.c_str(), out.c_str(), moved);
  return 0;
}

// Random perturbations that create DRC violations, for parity testing against KiCad's DRC:
// tracks between random pads, vias at random places, and small footprint moves.
int cmd_perturb(const std::string& in, const std::string& out, std::uint64_t seed, int tracks, int vias, int moves) {
  auto lb = tmk::io::read_board_file(in);
  tmk::io::BoardEditor ed(lb, seed);
  const auto& b = lb.board;
  const tmk::RngStream rng(seed, 0x9e27u, 0);
  std::uint64_t k = 0;
  auto u = [&](std::uint64_t n) { return n ? rng.u64(k++) % n : 0; };
  const auto bb = b.edge_bbox().empty() ? tmk::geom::Box{0, 0, 100'000'000, 100'000'000} : b.edge_bbox();
  auto rnd_pt = [&]() {
    return tmk::model::Point{bb.x0 + static_cast<tmk::Coord>(u(static_cast<std::uint64_t>(bb.x1 - bb.x0))),
                             bb.y0 + static_cast<tmk::Coord>(u(static_cast<std::uint64_t>(bb.y1 - bb.y0)))};
  };
  static const tmk::Coord widths[] = {80'000, 100'000, 150'000, 200'000, 250'000, 400'000};
  for (int i = 0; i < tracks && !b.pads.empty(); ++i) {
    const auto& p = b.pads[u(b.pads.size())];
    const tmk::model::Point a = p.pos;
    const tmk::model::Point c{a.x + static_cast<tmk::Coord>(u(6'000'000)) - 3'000'000, a.y + static_cast<tmk::Coord>(u(6'000'000)) - 3'000'000};
    int layer = 0;
    for (int l = 0; l < b.copper_count(); ++l)
      if (p.copper & tmk::model::layer_bit(l)) { layer = l; break; }
    ed.add_track({a, c, widths[u(6)], layer, p.net, false, tmk::sexpr::kNoNode});
  }
  static const tmk::Coord vsizes[][2] = {{600'000, 300'000}, {800'000, 400'000}, {450'000, 300'000}, {300'000, 200'000}};
  for (int i = 0; i < vias; ++i) {
    const auto& vs = vsizes[u(4)];
    const tmk::model::NetId net = static_cast<tmk::model::NetId>(u(b.nets.size()));
    ed.add_via({rnd_pt(), vs[0], vs[1], 0, b.copper_count() - 1, tmk::model::ViaType::Through, net, false, tmk::sexpr::kNoNode});
  }
  for (int i = 0; i < moves && !b.footprints.empty(); ++i) {
    const std::size_t fi = u(b.footprints.size());
    const auto& f = b.footprints[fi];
    if (f.locked) continue;
    ed.move_footprint(fi, {f.pos.x + static_cast<tmk::Coord>(u(3'000'000)) - 1'500'000, f.pos.y + static_cast<tmk::Coord>(u(3'000'000)) - 1'500'000}, f.angle);
  }
  ed.save(out);
  return 0;
}

int cmd_drc(const std::string& path, const std::string& json_out, tmk::Coord epsilon, bool linear_zones, bool refill) {
  const auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  tmk::drc::DrcOptions opt;
  opt.epsilon = epsilon;
  opt.linear_zone_tests = linear_zones;
  // As kicad-cli's --refill-zones: judge the fills the current copper would get, not the stored ones (doc 05 §36).
  tmk::drc::RefillResult refilled;
  if (refill) {
    refilled = tmk::drc::refill_zones(lb.board, rules);
    std::printf("zones refilled           %d (%d islands removed)\n", refilled.zones, refilled.islands_removed);
    for (const auto& w : refilled.warnings) std::printf("warning: %s\n", w.c_str());
  }
  const auto rep = tmk::drc::run_drc(refill ? refilled.board : lb.board, rules, opt);
  for (const auto& [type, n] : rep.counts()) std::printf("%-24s %d\n", type.c_str(), n);
  // KiCad's starved_thermal, from the fills judged above; listed here only (the JSON keeps the parity-checked types).
  const auto& judged = refill ? refilled.board : lb.board;
  const auto starved = tmk::drc::starved_thermals(judged, rules);
  if (!starved.empty()) std::printf("%-24s %zu\n", "starved_thermal", starved.size());
  for (const auto& st : starved) {
    const auto& pad = judged.pads[static_cast<std::size_t>(st.pad)];
    const std::string ref = pad.footprint >= 0 ? judged.footprints[static_cast<std::size_t>(pad.footprint)].reference : "";
    std::printf("  pad %s.%s on %s: %d spokes, %d into an island only it reaches\n", ref.c_str(), pad.number.c_str(),
                judged.layers[static_cast<std::size_t>(judged.copper[static_cast<std::size_t>(st.layer)])].name.c_str(), st.spokes, st.island_spokes);
  }
  for (const auto& w : rep.warnings) std::printf("warning: %s\n", w.c_str());
  if (!json_out.empty()) tmk::drc::write_drc_json(rep, json_out);
  return rep.violations.empty() && rep.unconnected.empty() ? 0 : 5;
}

// Component-aware layout rules (design doc 15 §7): detections, bound roles and every rule's status. Read-only.
int cmd_rules(const std::string& path, const std::string& mode_s, const std::string& json_out, const std::string& dru_out, const std::string& roles_from,
              const std::string& catalogue_path, const std::string& override_path, const std::string& parts_path) {
  namespace cr = tmk::crules;
  const auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  const cr::Mode mode = cr::parse_mode(mode_s);
  cr::Catalogue own;
  if (!catalogue_path.empty()) own = cr::load_catalogue_file(catalogue_path);
  const cr::Catalogue& cat = catalogue_path.empty() ? cr::builtin_catalogue() : own;
  cr::PartLibrary own_parts;
  if (!parts_path.empty()) own_parts = cr::load_part_library_file(parts_path);
  const cr::PartLibrary& plib = parts_path.empty() ? cr::builtin_part_library() : own_parts;
  cr::Overrides ov;
  if (!override_path.empty()) ov = cr::load_overrides_file(override_path, cat);
  const cr::Overrides* ovp = override_path.empty() ? nullptr : &ov;
  std::vector<cr::PartMatch> pmatches;
  const auto enriched = cr::enrich_board_pins(lb.board, plib, &pmatches);
  const auto pkos = cr::generate_part_keepouts(enriched, plib);
  cr::Detection det;
  if (!roles_from.empty()) {
    // Detect and bind on another version of the same board (e.g. the input of a placement), measure on this one:
    // binding that depends on positions (regulator caps) then names the same parts in both.
    const auto ref = tmk::io::read_board_file(roles_from);
    const auto& a = ref.board;
    bool same = a.footprints.size() == lb.board.footprints.size() && a.pads.size() == lb.board.pads.size() && a.nets.size() == lb.board.nets.size();
    for (std::size_t i = 0; same && i < a.footprints.size(); ++i) same = a.footprints[i].reference == lb.board.footprints[i].reference;
    for (std::size_t i = 0; same && i < a.nets.size(); ++i) same = a.nets[i].name == lb.board.nets[i].name;
    if (!same) throw std::runtime_error("--roles-from: " + roles_from + " is not the same board (footprints, pads or nets differ)");
    const auto ref_enriched = cr::enrich_board_pins(a, plib);
    det = cr::detect(ref_enriched, cat, ovp);
  } else {
    det = cr::detect(enriched, cat, ovp);
  }
  const cr::Evaluation ev = cr::evaluate(enriched, &rules, cat, det, mode);
  std::fputs(cr::report_text(enriched, cat, det, ev).c_str(), stdout);
  if (!pmatches.empty()) std::fputs(cr::part_matches_text(enriched, plib, pmatches, pkos).c_str(), stdout);
  if (!json_out.empty()) {
    auto j = cr::report_json(enriched, cat, det, ev);
    if (!pmatches.empty()) j["part_library"] = cr::part_matches_json(enriched, plib, pmatches, pkos);
    std::ofstream(json_out) << j.dump(1) << "\n";
  }
  if (!dru_out.empty()) {
    std::ofstream(dru_out) << cr::dru_sidecar(enriched, cat, det);
    std::printf("generated custom rules written to %s\n", dru_out.c_str());
  }
  return 0;
}

int cmd_parts(const std::string& board_path, const std::string& show_id, const std::string& json_out, const std::string& parts_path) {
  namespace cr = tmk::crules;
  cr::PartLibrary own;
  if (!parts_path.empty()) own = cr::load_part_library_file(parts_path);
  const cr::PartLibrary& lib = parts_path.empty() ? cr::builtin_part_library() : own;
  if (!show_id.empty()) {
    const cr::PartSpec* p = lib.find(show_id);
    if (!p) throw std::invalid_argument("parts: unknown part '" + show_id + "' (run 'tracemaker parts' to list built-in parts)");
    std::fputs(cr::part_detail_text(*p).c_str(), stdout);
    return 0;
  }
  if (!board_path.empty()) {
    const auto lb = tmk::io::read_board_file(board_path);
    std::vector<cr::PartMatch> matches;
    const auto enriched = cr::enrich_board_pins(lb.board, lib, &matches);
    const auto kos = cr::generate_part_keepouts(enriched, lib);
    std::fputs(cr::part_matches_text(enriched, lib, matches, kos).c_str(), stdout);
    if (!json_out.empty()) std::ofstream(json_out) << cr::part_matches_json(enriched, lib, matches, kos).dump(1) << "\n";
    return 0;
  }
  std::fputs(cr::part_library_list_text(lib).c_str(), stdout);
  if (!json_out.empty()) std::ofstream(json_out) << (parts_path.empty() ? std::string(cr::builtin_part_library_json()) : nlohmann::json::parse(std::ifstream(parts_path)).dump(1) + "\n");
  return 0;
}

// A copy of a board with `count` copper layers (BoardEditor::set_copper_layer_count), its project files beside it so KiCad and the
// router read the same rules: the boards `route --try-layers` routes, for judging each count on its own (doc 05 §53).
int cmd_layers(const std::string& in, int count, const std::string& out) {
  namespace fs = std::filesystem;
  auto lb = tmk::io::read_board_file(in);
  const int had = lb.board.copper_count();
  std::string why;
  std::vector<std::string> notes;
  tmk::io::BoardEditor ed(lb);
  if (!ed.set_copper_layer_count(count, &why, &notes)) {
    std::fprintf(stderr, "error: %d copper layers: %s\n", count, why.c_str());
    return 1;
  }
  ed.save(out);
  for (const char* ext : {".kicad_pro", ".kicad_dru"})
    if (const fs::path src = fs::path(in).replace_extension(ext); fs::exists(src)) fs::copy_file(src, fs::path(out).replace_extension(ext), fs::copy_options::overwrite_existing);
  std::printf("%s: %d -> %d copper layers, written to %s\n", in.c_str(), had, count, out.c_str());
  for (const auto& n : notes) std::printf("  %s\n", n.c_str());
  return 0;
}

// What route --fit-rules would relax on a board (doc 20 §2.8): read-only.
int cmd_fit_rules(const std::string& path, const std::string& from, const std::string& json_out) {
  auto rules = tmk::io::read_design_rules(path);
  const auto ref = tmk::io::read_board_file(from.empty() ? path : from);
  const auto fit = tmk::drc::fit_rules(ref.board, rules);
  nlohmann::json out{{"board", path}, {"reference", from.empty() ? path : from}, {"violations", fit.violations}, {"changes", nlohmann::json::array()}};
  std::printf("%s: %d errors of the fitted kinds on %s, %zu values to relax\n", path.c_str(), fit.violations, from.empty() ? "its own copper" : from.c_str(), fit.changes.size());
  for (const auto& c : fit.changes) {
    std::printf("  %-34s %.4g mm -> %.4g mm  (%d %s)\n", c.rule.c_str(), tmk::nm_to_mm(c.from), tmk::nm_to_mm(c.to), c.evidence, c.note.empty() ? "violations" : c.note.c_str());
    out["changes"].push_back({{"rule", c.rule}, {"from_mm", tmk::nm_to_mm(c.from)}, {"to_mm", tmk::nm_to_mm(c.to)}, {"evidence", c.evidence}, {"note", c.note}});
  }
  {  // The mask openings, as `route --fit-rules` judges them (route/obstacles.hpp).
    auto own = tmk::io::read_board_file(path).board;
    auto ref_board = ref.board;
    const tmk::route::Obstacles obs(own, rules), ref_obs(ref_board, rules);
    const int bridged = obs.bridged_mask_openings(), drawn = obs.mask_graphics_over_pads(), crossed = ref_obs.mask_openings_over_tracks();
    if (bridged > 0) std::printf("  %d pad mask openings already expose another net's pad: they would no longer keep tracks out\n", bridged);
    if (drawn > 0) std::printf("  %d mask openings drawn as graphics lie over pads: mask graphics would no longer keep tracks out\n", drawn);
    if (crossed > 0) std::printf("  %d pad mask openings have another net's track or via in them on the reference%s\n", crossed, crossed >= tmk::drc::FitOptions{}.min_evidence ? ": pad openings would no longer keep tracks out" : " (too few: nothing relaxed)");
    out["bridged_mask_openings"] = bridged;
    out["mask_graphics_over_pads"] = drawn;
    out["mask_openings_over_tracks"] = crossed;
  }
  if (!json_out.empty()) std::ofstream(json_out) << out.dump(1) << "\n";
  return 0;
}

// Pins that cannot get out past the board's fixed copper (doc 20 §2.4): every pad of a net with more than one pad, or the named
// ones, flood-filled for a way out for a track of its net class.
int cmd_walled(const std::string& path, const std::vector<std::string>& pins, bool soft_zones, bool via_in_pad, const std::string& json_out) {
  const auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  const auto& b = lb.board;
  tmk::analysis::EscapeOptions eo;
  eo.soft = soft_zones;
  eo.via_in_pad = via_in_pad;
  const tmk::analysis::EscapeAnalyser ea(b, rules, eo);
  std::vector<int> net_pads(b.nets.size(), 0);
  for (const auto& p : b.pads)
    if (p.net > 0 && static_cast<std::size_t>(p.net) < net_pads.size()) ++net_pads[static_cast<std::size_t>(p.net)];
  nlohmann::json out{{"board", path}, {"walled_in", nlohmann::json::array()}, {"soft_only", nlohmann::json::array()}, {"class_only", nlohmann::json::array()}};
  int analysed = 0;
  for (std::size_t i = 0; i < b.pads.size(); ++i) {
    const auto& p = b.pads[i];
    const std::string label = tmk::analysis::pad_label(b, static_cast<int>(i));
    if (!pins.empty() ? std::find(pins.begin(), pins.end(), label) == pins.end() : (p.net <= 0 || net_pads[static_cast<std::size_t>(p.net)] < 2)) continue;
    const auto e = ea.run(static_cast<int>(i));
    if (!e.analysed) continue;
    ++analysed;
    const bool class_only = !e.enclosed && (e.neck_width > 0 || e.small_via_fits);
    if (!e.enclosed && !e.soft_only && !class_only) {
      if (!pins.empty()) std::printf("  %s\n", e.text.c_str());
      continue;
    }
    std::printf("  %s\n", e.text.c_str());
    out[e.enclosed ? "walled_in" : e.soft_only ? "soft_only" : "class_only"].push_back(
        {{"pin", label}, {"walls", e.walls}, {"neck_mm", tmk::nm_to_mm(e.neck_width)}, {"via_in_pad_fits", e.via_in_pad_fits}, {"text", e.text}});
  }
  out["pins"] = analysed;
  std::printf("%s: %d pins, %zu walled in by fixed copper, %zu only for their class's track or via, %zu only by zone fills or copper graphics\n", path.c_str(), analysed,
              out["walled_in"].size(), out["class_only"].size(), out["soft_only"].size());
  if (!json_out.empty()) std::ofstream(json_out) << out.dump(1) << "\n";
  return 0;
}

// Cut test of a routed board (doc 05 §67): over-full cuts prove that this topology cannot meet the rules, a via without room that
// it cannot be fixed by moving the via inside its cell.
int cmd_cuts(const std::string& path, const std::string& rules_from, double clearance_mm, double max_gap_mm, const std::string& json_out) {
  const auto lb = tmk::io::read_board_file(path);
  auto rules = tmk::io::read_design_rules(rules_from.empty() ? path : rules_from);
  if (clearance_mm >= 0) {  // judge against another clearance (every class and the board minimum)
    for (auto& c : rules.classes) c.clearance = tmk::mm_to_nm(clearance_mm);
    rules.minimums.clearance = tmk::mm_to_nm(clearance_mm);
  }
  tmk::route::CutTestOptions opt;
  opt.max_gap = tmk::mm_to_nm(max_gap_mm);
  const auto r = tmk::route::cut_test(lb.board, rules, opt);
  const auto& b = lb.board;
  auto net = [&](tmk::model::NetId n) { return n > 0 && static_cast<std::size_t>(n) < b.nets.size() ? b.nets[static_cast<std::size_t>(n)].name : std::string(); };
  auto feat = [&](const tmk::route::CutFeature& f) {
    nlohmann::json j{{"kind", f.via ? "via" : "pad"}, {"x_mm", tmk::nm_to_mm(f.pos.x)}, {"y_mm", tmk::nm_to_mm(f.pos.y)}, {"net", net(f.net)}};
    if (!f.via) {
      const auto& p = b.pads[static_cast<std::size_t>(f.index)];
      if (p.footprint >= 0) j["pad"] = b.footprints[static_cast<std::size_t>(p.footprint)].reference + "." + p.number;
    }
    return j;
  };
  nlohmann::json out{{"board", path}, {"cuts", r.cuts}, {"crossings_cancelled", r.crossings_cancelled}, {"s_star", r.s_star}};
  out["overfull"] = nlohmann::json::array();
  for (const auto& c : r.overfull) {
    nlohmann::json w = nlohmann::json::array();
    for (auto n : c.wires) w.push_back(net(n));
    out["overfull"].push_back({{"layer", b.copper_name(c.layer)}, {"a", feat(c.a)}, {"b", feat(c.b)}, {"gap_mm", tmk::nm_to_mm(c.gap)},
                               {"need_mm", tmk::nm_to_mm(c.need)}, {"wires", w}});
  }
  out["vias_without_room"] = nlohmann::json::array();
  for (int vi : r.vias_without_room) {
    const auto& v = b.vias[static_cast<std::size_t>(vi)];
    out["vias_without_room"].push_back({{"x_mm", tmk::nm_to_mm(v.pos.x)}, {"y_mm", tmk::nm_to_mm(v.pos.y)}, {"net", net(v.net)}});
  }
  int pad_pad_empty = 0;
  for (const auto& c : r.overfull) pad_pad_empty += !c.a.via && !c.b.via && c.wires.empty();
  std::printf("%s: %d cuts, %zu over-full (%d between two pads with no wire: the board's own), %zu vias without room, s* %.3f\n", path.c_str(), r.cuts,
              r.overfull.size(), pad_pad_empty, r.vias_without_room.size(), r.s_star);
  for (const auto& v : out["vias_without_room"]) std::printf("  via without room: %s at (%.3f, %.3f)\n", v["net"].get<std::string>().c_str(), v["x_mm"].get<double>(), v["y_mm"].get<double>());
  if (!json_out.empty()) std::ofstream(json_out) << out.dump(1) << "\n";
  return 0;
}

int cmd_route(tmk::app::RouteJob job) {
  job.log = [](const std::string& line) {
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
  };
  return tmk::app::run_route_job(std::move(job)).exit_code();
}

// Prints the fixed-obstacle legality map around a pad (router debugging): '.' free for its net, '#' blocked,
// '+' the pad centre.
int cmd_debug_pad(const std::string& path, const std::string& ref, const std::string& num, double pitch_mm, double radius_mm, double width_mm,
                  bool via_map) {
  auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  tmk::model::Board b = lb.board;
  tmk::route::Obstacles obs(b, rules);
  for (const auto& p : b.pads) {
    const auto& fp = b.footprints[static_cast<std::size_t>(p.footprint)];
    if (fp.reference != ref || p.number != num) continue;
    const auto& nc = rules.class_for(b.nets[static_cast<std::size_t>(p.net)].name);
    const tmk::Coord hw = width_mm > 0 ? static_cast<tmk::Coord>(width_mm * 5e5) : std::max(nc.track_width, rules.minimums.track_width) / 2;
    const tmk::Coord pitch = static_cast<tmk::Coord>(pitch_mm * 1e6);
    const int n = static_cast<int>(radius_mm / pitch_mm);
    for (int l = 0; l < b.copper_count(); ++l) {
      if (!(p.copper & tmk::model::layer_bit(l))) continue;
      std::printf("%s.%s net %s layer %s hw %.3f mm; centre inside board: %d; outline points %zu\n", ref.c_str(), num.c_str(),
                  b.nets[static_cast<std::size_t>(p.net)].name.c_str(), b.copper_name(l).c_str(), tmk::nm_to_mm(hw), obs.inside_board(p.pos, 0),
                  obs.outline().size());
      for (int y = -n; y <= n; ++y) {
        std::string row;
        for (int x = -n; x <= n; ++x) {
          const tmk::geom::Point q{p.pos.x + x * pitch, p.pos.y + y * pitch};
          const auto code = obs.fixed_code(q, l, hw, 0, p.net);
          row += (x == 0 && y == 0) ? '+' : (code == tmk::route::Obstacles::kFree || code == p.net) ? '.' : '#';
        }
        std::printf("%s\n", row.c_str());
      }
    }
    if (via_map) {  // where a through via of the pad's net (net-class size) passes the fixed-copper checks
      const tmk::Coord drill = std::max(nc.via_drill, rules.minimums.through_hole_diameter);
      const tmk::Coord dia = std::max({nc.via_diameter, rules.minimums.via_diameter, drill + 2 * rules.minimums.via_annular_width});
      std::printf("via %.3f / %.3f mm (V legal)\n", tmk::nm_to_mm(dia), tmk::nm_to_mm(drill));
      for (int l = 0; l < b.copper_count(); ++l)
        std::printf("  centre layer %s: code %d\n", b.copper_name(l).c_str(), static_cast<int>(obs.fixed_code(p.pos, l, dia / 2, 0, p.net, true)));
      std::printf("  hole_to_hole %.3f, hole_clearance %.3f, via code %d\n", tmk::nm_to_mm(rules.minimums.hole_to_hole), tmk::nm_to_mm(rules.minimums.hole_clearance),
                  static_cast<int>(obs.fixed_via_code(p.pos, dia, drill, 0, p.net)));
      for (int y = -n; y <= n; ++y) {
        std::string row;
        for (int x = -n; x <= n; ++x) {
          const tmk::geom::Point q{p.pos.x + x * pitch, p.pos.y + y * pitch};
          const auto code = obs.fixed_via_code(q, dia, drill, 0, p.net);
          row += (x == 0 && y == 0) ? '+' : (code == tmk::route::Obstacles::kFree || code == p.net) ? 'V' : '#';
        }
        std::printf("%s\n", row.c_str());
      }
    }
    return 0;
  }
  std::fprintf(stderr, "pad not found\n");
  return 1;
}

// Differential pairs of a routed board (doc 05 §15): per pair the coupled share of its track length, the gap it
// keeps, the intra-pair skew and vias. Pairs: KiCad's by name, plus any given as "NET_A,NET_B".
int cmd_pairs(const std::string& path, const std::vector<std::string>& extra, const std::string& json_path) {
  auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  tmk::model::Board b = lb.board;
  tmk::route::Obstacles obs(b, rules);
  auto pairs = tmk::route::named_pairs(b, obs.rules());
  for (const auto& e : extra) {
    const auto comma = e.find(',');
    if (comma == std::string::npos) throw std::runtime_error("--pair wants NET_A,NET_B: " + e);
    auto id = [&](const std::string& name) {
      for (std::size_t i = 1; i < b.nets.size(); ++i)
        if (b.nets[i].name == name) return static_cast<tmk::model::NetId>(i);
      throw std::runtime_error("no net " + name);
    };
    pairs.emplace_back(id(e.substr(0, comma)), id(e.substr(comma + 1)));
  }
  nlohmann::json j = nlohmann::json::array();
  std::printf("%-28s %9s %9s %8s %9s %9s %8s %5s\n", "pair", "len_mm", "coupled", "gap_mm", "gap_min", "target", "skew_mm", "vias");
  for (const auto& [na, nb] : pairs) {
    const auto pr = tmk::route::pair_rule(b, rules, obs.rules(), na, nb);
    const auto st = tmk::route::measure_pair(b.tracks, b.vias, na, nb, tmk::route::coupled_threshold(pr));
    const std::string name = b.nets[static_cast<std::size_t>(na)].name + " / " + b.nets[static_cast<std::size_t>(nb)].name;
    std::printf("%-28s %9.2f %8.1f%% %8.3f %9.3f %9.3f %8.3f %2d/%-2d\n", name.c_str(), (st.length_a + st.length_b) / 2e6, 100 * st.coupled_share(),
                st.gap_median / 1e6, st.gap_min / 1e6, tmk::nm_to_mm(pr.gap), st.skew() / 1e6, st.vias_a, st.vias_b);
    j.push_back({{"net_a", b.nets[static_cast<std::size_t>(na)].name}, {"net_b", b.nets[static_cast<std::size_t>(nb)].name},
                 {"length_a_mm", st.length_a / 1e6}, {"length_b_mm", st.length_b / 1e6}, {"coupled_share", st.coupled_share()},
                 {"coupled_a_mm", st.coupled_a / 1e6}, {"coupled_b_mm", st.coupled_b / 1e6}, {"gap_median_mm", st.gap_median / 1e6},
                 {"gap_min_mm", st.gap_min / 1e6}, {"target_gap_mm", tmk::nm_to_mm(pr.gap)}, {"width_mm", tmk::nm_to_mm(pr.width)},
                 {"gap_source", pr.source}, {"skew_mm", st.skew() / 1e6}, {"vias_a", st.vias_a}, {"vias_b", st.vias_b}});
  }
  if (!json_path.empty()) std::ofstream(json_path) << nlohmann::json{{"board", path}, {"pairs", j}}.dump(1) << "\n";
  return 0;
}

// Buses of a routed board (doc 05 §38): per group the members routed, their vias, layers and lengths, and the skew
// against the limit. Groups as in `route`: --bus NAME=PATTERN, --buses for detection, --bus-skew-mm.
int cmd_buses(const std::string& path, const std::vector<std::string>& specs, bool detect, double skew_mm, const std::string& json_path) {
  const auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  std::vector<std::string> notes;
  const auto groups = tmk::app::resolve_buses(lb.board, rules, specs, detect, skew_mm, &notes);
  for (const auto& n : notes) std::printf("%s\n", n.c_str());
  const auto joined = tmk::route::nets_joined(lb.board, rules);
  nlohmann::json j = nlohmann::json::array();
  bool ok = true;
  for (const auto& g : groups) {
    std::string line;
    j.push_back(tmk::app::bus_report(lb.board, rules, joined, g, &line));
    std::printf("%s\n", line.c_str());
    std::printf("  %-28s %7s %9s %7s %5s  %s\n", "net", "routed", "len_mm", "via_mm", "vias", "layers");
    for (const auto& m : j.back()["members"]) {
      std::string layers;
      for (const auto& l : m["layers"]) layers += (layers.empty() ? "" : " ") + l.get<std::string>();
      std::printf("  %-28s %7s %9.3f %7.3f %5d  %s%s\n", m["net"].get<std::string>().c_str(), m["routed"].get<bool>() ? "yes" : "no", m["length_mm"].get<double>(),
                  m["via_length_mm"].get<double>(), m["vias"].get<int>(), layers.c_str(), m["routed"].get<bool>() && !m["followed"].get<bool>() ? "  (left the bus)" : "");
    }
    if (j.back()["within_skew"].is_boolean() && !j.back()["within_skew"].get<bool>()) ok = false;
  }
  if (groups.empty()) std::printf("no buses\n");
  if (!json_path.empty()) std::ofstream(json_path) << nlohmann::json{{"board", path}, {"buses", j}}.dump(1) << "\n";
  return ok ? 0 : 4;  // 4: a group with a skew limit is over it or not completely routed
}

// The viewer's address and who may use it (issue #4, D116): this machine only unless asked, a token when it is not.
tmk::server::ServerOptions viewer_options(const std::string& host, int port, const std::string& token, bool insecure) {
  tmk::server::ServerOptions so;
  so.host = host.empty() ? tmk::server::default_host() : host;
  so.port = static_cast<std::uint16_t>(port);
  so.token = token;
  so.allow_open = insecure;
  return so;
}
void print_viewer_notice(const tmk::server::ViewerServer& server) {
  if (const auto notice = server.notice(); !notice.empty()) std::printf("warning: %s\n", notice.c_str());
}

// `return-paths`: the reference-return audit of selected nets on a board as it is (issue #7, doc 05 §42). Read-only. Exit 4 with --strict when
// any net has a warning. With --view the board and each net's return path are served to the live viewer until interrupted.
int cmd_return_paths(const std::string& path, tmk::analysis::ReturnPathOptions opt, bool refill_flag, bool strict, const std::string& json_path, bool view, int view_port,
                     const std::string& view_host, const std::string& view_token, bool view_insecure) {
  const auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  if (opt.diff_pairs) {
    const tmk::drc::RuleEngine re(lb.board, rules);
    opt.pair_nets = tmk::route::named_pairs(lb.board, re);
  }
  opt.refill_always = refill_flag;
  if (opt.name_patterns.empty() && opt.net_classes.empty() && !opt.diff_pairs) {
    std::fprintf(stderr, "error: no nets selected: give --nets PATTERNS, --netclass NAMES or --diff-pairs\n");
    return 1;
  }
  const auto rep = tmk::analysis::analyse_return_paths(lb.board, rules, opt);
  for (const auto& l : tmk::analysis::return_path_lines(lb.board, rep)) std::printf("%s\n", l.c_str());
  if (rep.nets.empty()) std::printf("no nets matched\n");
  if (!json_path.empty()) std::ofstream(json_path) << tmk::analysis::return_path_json(lb.board, rep).dump(1) << "\n";
  bool warned = false;
  for (const auto& n : rep.nets) warned = warned || !n.warnings.empty();
  if (view) {
    tmk::server::ViewerServer server(viewer_options(view_host, view_port, view_token, view_insecure));
    server.publish(tmk::server::board_snapshot_json(lb.board, std::filesystem::path(path).filename().string()));
    for (const auto& n : rep.nets) server.publish(tmk::analysis::return_path_message(lb.board, n));
    std::printf("live view: %s (Ctrl-C to quit)\n", server.url().c_str());
    print_viewer_notice(server);
    std::fflush(stdout);
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  return strict && warned ? 4 : 0;
}

// `footprint-check`: every footprint of a board against datasheet land patterns from a reference library of trusted brands (issue #5, doc 05 §43).
// Read-only. Exit 4 when a footprint differs from its datasheet (and, with --strict, on any warning). With --view the board and the findings are
// served to the live viewer until interrupted.
int cmd_footprint_check(const std::string& path, const std::string& refs, const std::string& trusted_file, bool trust_all, const tmk::analysis::FootprintCheckOptions& opt, bool all,
                        bool strict, const std::string& json_path, bool view, int view_port, const std::string& view_host, const std::string& view_token,
                        bool view_insecure) {
  const auto lb = tmk::io::read_board_file(path);
  auto lib = tmk::analysis::load_references(refs, trusted_file);
  lib.trusted.trust_all = trust_all;
  const auto rep = tmk::analysis::check_footprints(lb.board, lib, opt);
  for (const auto& l : tmk::analysis::footprint_check_lines(rep, all)) std::printf("%s\n", l.c_str());
  if (!json_path.empty()) std::ofstream(json_path) << tmk::analysis::footprint_check_json(lb.board, rep).dump(1) << "\n";
  if (view) {
    tmk::server::ViewerServer server(viewer_options(view_host, view_port, view_token, view_insecure));
    server.publish(tmk::server::board_snapshot_json(lb.board, std::filesystem::path(path).filename().string()));
    server.publish(tmk::analysis::footprint_check_message(rep));
    std::printf("live view: %s (Ctrl-C to quit)\n", server.url().c_str());
    print_viewer_notice(server);
    std::fflush(stdout);
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  return rep.errors > 0 || (strict && rep.warnings > 0) ? 4 : 0;
}

// `advice-check`: read an advice file and check it against a board without routing (the refusals `route --advice` would give).
// `session`: a board session an agent can drive over MCP (standard input and output) or JSON lines (doc 19). Standard output carries the protocol only, so
// everything else goes to standard error. `--replay LOG` runs the calls of a log again and checks every result and state digest.
int cmd_session(const std::string& board, const std::string& out, std::uint64_t seed, long work_limit, int threads, bool use_gpu, const std::string& log, bool jsonl,
                const std::string& replay, bool view, int view_port, const std::string& view_host, const std::string& view_token, bool view_insecure) {
  tmk::session::SessionOptions so;
  so.in = board;
  so.out = out;
  so.seed = seed;
  so.work_limit = work_limit;
  so.threads = threads;
  so.gpu_device = tmk::app::default_gpu_device(use_gpu);
  so.log = log;
  std::unique_ptr<tmk::server::ViewerServer> server;
  if (view) {
    server = std::make_unique<tmk::server::ViewerServer>(viewer_options(view_host, view_port, view_token, view_insecure));
    so.sink = server.get();
  }
  tmk::session::Session session(so);
  if (server) {
    server->publish(tmk::server::board_snapshot_json(session.base(), std::filesystem::path(board).filename().string()));
    std::fprintf(stderr, "live view: %s\n", server->url().c_str());
    if (const auto notice = server->notice(); !notice.empty()) std::fprintf(stderr, "warning: %s\n", notice.c_str());
  }
  if (!replay.empty()) {
    const auto r = session.replay(replay);
    std::fprintf(stderr, "%s\n", r.message.c_str());
    return r.ok ? 0 : 1;
  }
  if (jsonl) tmk::session::run_jsonl(session, std::cin, std::cout);
  else tmk::session::run_mcp(session, std::cin, std::cout);
  return 0;
}

int cmd_advice_check(const std::string& board_path, const std::string& advice_path, const std::string& json_path) {
  const auto lb = tmk::io::read_board_file(board_path);
  const auto adv = tmk::advice::load_advice_file(advice_path);
  const auto ap = tmk::advice::apply_advice(adv, lb.board);
  std::printf("%s: %zu hint%s, %d advised variant%s\n", advice_path.c_str(), ap.report["hints"].size(), ap.report["hints"].size() == 1 ? "" : "s", ap.set.variants,
              ap.set.variants == 1 ? "" : "s");
  if (!adv.note.empty()) std::printf("  note: %s\n", adv.note.c_str());
  for (const auto& h : ap.report["hints"]) std::printf("  %-10s %s\n", h["kind"].get<std::string>().c_str(), h["text"].get<std::string>().c_str());
  for (const auto& w : ap.warnings) std::printf("  warning: %s\n", w.c_str());
  if (!json_path.empty()) std::ofstream(json_path) << ap.report.dump(1) << "\n";
  return 0;
}

int cmd_escape(const std::string& path, const std::string& json_path, bool flow, bool soft_zones, double vias_off_pads_below_mm) {
  auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  tmk::model::Board b = lb.board;
  tmk::route::Obstacles obs(b, rules);
  // The same obstacle semantics as `route` with these options.
  obs.set_soft_zones(soft_zones);
  obs.set_vias_off_pads(vias_off_pads_below_mm > 0, static_cast<tmk::Coord>(vias_off_pads_below_mm * 1e6));
  for (const auto& w : obs.rules().warnings()) std::printf("warning: %s\n", w.c_str());
  const tmk::route::EscapeAnalysisOptions eao;
  const auto parts = tmk::route::analyse_escapes(b, rules, obs, eao);
  nlohmann::json j = nlohmann::json::array();
  int dead = 0, pins = 0, satisfied = 0;
  for (const auto& pe : parts) {
    pins += pe.pins;
    satisfied += pe.satisfied;
    dead += static_cast<int>(pe.dead.size());
    std::printf("%-10s pitch %.3f mm: %d of %d pins escape", pe.ref.c_str(), tmk::nm_to_mm(pe.pitch), pe.escapable, pe.pins);
    if (pe.satisfied > 0) std::printf(" (%d more already connected)", pe.satisfied);
    std::printf("%s\n", pe.dead.empty() ? "" : "; dead:");
    std::map<std::string, std::vector<std::string>> by_reason;
    for (const auto& d : pe.dead) by_reason[d.reason].push_back(b.pads[static_cast<std::size_t>(d.pad)].number);
    nlohmann::json jd = nlohmann::json::array();
    for (const auto& [why, nums] : by_reason) {
      std::string list;
      for (std::size_t k = 0; k < nums.size() && k < 12; ++k) list += (k ? " " : "") + nums[k];
      if (nums.size() > 12) list += " ...";
      std::printf("    %zu pins, %s: %s\n", nums.size(), why.c_str(), list.c_str());
      jd.push_back({{"reason", why}, {"pins", nums}});
    }
    if (!pe.hint.empty()) std::printf("    hint: %s\n", pe.hint.c_str());
    j.push_back({{"ref", pe.ref}, {"pitch_mm", tmk::nm_to_mm(pe.pitch)}, {"pins", pe.pins}, {"escapable", pe.escapable}, {"satisfied", pe.satisfied},
                 {"dead", jd}, {"hint", pe.hint}});
  }
  std::printf("%zu dense packages, %d pins to route, %d cannot escape on the analysis lattice (%.3f mm)%s\n", parts.size(), pins, dead,
              tmk::nm_to_mm(eao.lattice), soft_zones ? ", fills ignored" : "");
  nlohmann::json jf;
  if (flow) {
    // Escape plan v2 at the net classes' rules (the router's strict-pass width, clearance and class via).
    std::map<tmk::model::NetId, int> on_net;
    for (const auto& p : b.pads)
      if (p.net > 0) ++on_net[p.net];
    std::vector<char> needs(b.pads.size(), 0);
    for (std::size_t i = 0; i < b.pads.size(); ++i) needs[i] = b.pads[i].net > 0 && on_net[b.pads[i].net] > 1;
    auto nc = [&](tmk::model::NetId n) -> const tmk::model::NetClass& { return rules.class_for(b.nets[static_cast<std::size_t>(n)].name); };
    auto width = [&](tmk::model::NetId n) { return std::max(nc(n).track_width, rules.minimums.track_width); };
    auto via_d = [&](tmk::model::NetId n) {
      const tmk::Coord drill = std::max(nc(n).via_drill, rules.minimums.through_hole_diameter);
      return std::max({nc(n).via_diameter, rules.minimums.via_diameter, drill + 2 * rules.minimums.via_annular_width});
    };
    auto via_drill = [&](tmk::model::NetId n) { return std::max(nc(n).via_drill, rules.minimums.through_hole_diameter); };
    auto ok = [](std::int32_t c, tmk::model::NetId n) { return c == tmk::route::Obstacles::kFree || c == static_cast<std::int32_t>(n); };
    tmk::route::FlowEscapeInput in;
    in.width = width;
    in.clearance = [&](tmk::model::NetId n) { return std::max(nc(n).clearance, rules.minimums.clearance); };
    in.via = via_d;
    in.keep = [&](tmk::model::NetId n) { return width(n) + std::max(nc(n).clearance, rules.minimums.clearance); };
    // The router's custom-rule limits, as in its own escape planning (doc 05 §34).
    const auto& re = obs.rules();
    in.track_free = [&](int l, tmk::geom::Point p, tmk::model::NetId n) {
      return re.track_allowed(n, l) && ok(obs.fixed_code(p, l, width(n) / 2, 0, n), n) &&
             !obs.track_disallowed(tmk::geom::Shape::point(p, width(n) / 2), l, width(n), n);
    };
    in.via_free = [&](tmk::geom::Point p, tmk::model::NetId n) {
      return re.via_allowed(n) && !re.via_rule_hits_own_tracks(n) && ok(obs.fixed_via_code(p, via_d(n), via_drill(n), 0, n), n) &&
             !obs.via_disallowed(p, via_d(n), n, 0, b.copper_count() - 1, tmk::model::ViaType::Through);
    };
    in.layers = b.copper_count();
    tmk::route::FlowEscapeStats fs;
    tmk::route::plan_escapes_flow(b, needs, in, {}, &fs);
    std::printf("escape plan v2: %d deep arrays\n", fs.arrays);
    jf = {{"arrays", fs.arrays}, {"rings", nlohmann::json::array()}, {"per_layer", fs.per_layer}};
    for (std::size_t r = 0; r < fs.rings.size(); ++r) {
      const auto& rp = fs.rings[r];
      std::printf("  ring %2zu: %4d pins: %4d pad layer, %4d via + other layer, %4d via only, %4d none\n", r + 1, rp.pins, rp.pad_layer, rp.other_layer,
                  rp.via_only, rp.none);
      jf["rings"].push_back({{"ring", r + 1}, {"pins", rp.pins}, {"pad_layer", rp.pad_layer}, {"other_layer", rp.other_layer}, {"via_only", rp.via_only}, {"none", rp.none}});
    }
    std::printf("  escapes per layer:");
    for (std::size_t l = 0; l < fs.per_layer.size(); ++l) std::printf(" %s %d", b.copper_name(static_cast<int>(l)).c_str(), fs.per_layer[l]);
    std::printf("\n");
  }
  if (!json_path.empty()) {
    nlohmann::json out{{"board", path},
                       {"parts", j},
                       {"pins", pins},
                       {"dead", dead},
                       {"satisfied", satisfied},
                       {"domain", {{"lattice_mm", tmk::nm_to_mm(eao.lattice)}, {"margin_mm", tmk::nm_to_mm(eao.margin)}, {"window_mm", tmk::nm_to_mm(eao.window)},
                                   {"soft_zones", soft_zones}, {"vias_off_pads_below_mm", vias_off_pads_below_mm}}}};
    if (flow) out["flow"] = jf;
    std::ofstream(json_path) << out.dump(1) << "\n";
  }
  return 0;
}

int cmd_debug_seg(const std::string& path, const std::vector<double>& v, int layer, double width_mm, const std::string& netname) {
  auto lb = tmk::io::read_board_file(path);
  const auto rules = tmk::io::read_design_rules(path);
  tmk::model::Board b = lb.board;
  tmk::route::Obstacles obs(b, rules);
  tmk::model::NetId net = 0;
  for (std::size_t i = 0; i < b.nets.size(); ++i)
    if (b.nets[i].name == netname) net = static_cast<tmk::model::NetId>(i);
  const tmk::geom::Point a{static_cast<tmk::Coord>(v[0] * 1e6), static_cast<tmk::Coord>(v[1] * 1e6)};
  const tmk::geom::Point e{static_cast<tmk::Coord>(v[2] * 1e6), static_cast<tmk::Coord>(v[3] * 1e6)};
  const tmk::Coord w = static_cast<tmk::Coord>(width_mm * 1e6);
  std::printf("segment_state %d (net %d)\n", obs.segment_state(a, e, layer, w, net, true, nullptr), static_cast<int>(net));
  const auto s = tmk::geom::Shape::segment(a, e, w / 2);
  for (const auto& it : obs.copper().items) {
    if (it.removed || !(it.layers & tmk::model::layer_bit(layer))) continue;
    for (const auto& sh : it.shapes) {
      const double g = tmk::geom::gap(s, sh);
      if (g < 1.0e6) std::printf("  item kind %d net %d gap %.4f mm\n", static_cast<int>(it.kind), static_cast<int>(it.net), g / 1e6);
    }
  }
  for (const auto& h : obs.copper().holes) {
    const double g = tmk::geom::gap(s, h.shape);
    if (g < 1.0e6) std::printf("  hole plated %d net %d clearance %.4f gap %.4f mm\n", h.plated ? 1 : 0, static_cast<int>(h.net), tmk::nm_to_mm(h.clearance), g / 1e6);
  }
  return 0;
}

// The options of a command as the options screen lists them, read from the command-line definitions.
std::vector<tmk::app::tui::Field> tui_fields(CLI::App& cmd) {
  std::vector<tmk::app::tui::Field> out;
  for (CLI::Option* o : cmd.get_options()) {
    if (o == cmd.get_help_ptr() || o->check_lname("config")) continue;  // the screen is the options file's editor
    tmk::app::tui::Field f;
    f.help = o->get_description();
    f.hidden = o->get_group().empty();
    const auto& longs = o->get_lnames();
    const auto& shorts = o->get_snames();
    if (o->get_expected_max() == 0) {  // a flag: one row, every spelling a state
      for (const auto& n : longs) f.spellings.push_back("--" + n);
      if (f.spellings.empty())
        for (const auto& n : shorts) f.spellings.push_back("-" + n);
      for (const auto& sp : f.spellings) f.label += (f.label.empty() ? "" : " / ") + sp;
    } else if (longs.empty() && shorts.empty()) {
      f.label = o->get_name();
      f.save = false;
    } else {
      f.arg = longs.empty() ? "-" + shorts.front() : "--" + longs.front();
      f.label = (shorts.empty() || longs.empty() ? "" : "-" + shorts.front() + ", ") + f.arg;
      f.key = longs.empty() ? std::string() : longs.front();
      o->capture_default_str();
      f.def = o->get_default_str();
      if (f.def == "[]" || f.def == "\"\"") f.def.clear();
    }
    if (f.label == "board" || f.arg == "--output") f.save = false;  // they belong to one run, not to a set of options
    if (!f.label.empty()) out.push_back(std::move(f));
  }
  return out;
}

// What the command-line parser says about `args` (subcommand first), without touching this process: the variables
// the options are bound to keep their defaults for the run that may follow. Empty if the arguments parse.
std::string cli_check(CLI::App& app, const std::vector<std::string>& args) {
#if defined(_WIN32)
  // No fork() on Windows: check required options without mutating bound variables.
  if (args.empty()) return {};
  const CLI::App* sub = app.get_subcommand_no_throw(args[0]);
  if (!sub) return {};
  auto has_flag = [&](const CLI::Option* opt) {
    if (opt->get_positional()) {
      for (std::size_t i = 1; i < args.size(); ++i)
        if (!args[i].empty() && args[i][0] != '-') return true;
      return false;
    }
    for (std::size_t i = 1; i < args.size(); ++i) {
      for (const auto& s : opt->get_snames())
        if (args[i] == "-" + s) return true;
      for (const auto& l : opt->get_lnames())
        if (args[i] == "--" + l || args[i].rfind("--" + l + "=", 0) == 0) return true;
    }
    return false;
  };
  for (const CLI::Option* opt : sub->get_options())
    if (opt->get_required() && !has_flag(opt)) return opt->get_name() + " is required";
  return {};
#else
  int fd[2];
  if (::pipe(fd) != 0) return {};
  std::fflush(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(fd[0]), ::close(fd[1]);
    return {};
  }
  if (pid == 0) {
    ::close(fd[0]);
    std::string msg;
    try {
      std::vector<std::string> rev(args.rbegin(), args.rend());
      app.clear();
      app.parse(rev);
    } catch (const CLI::ParseError& e) {
      msg = e.what();
    } catch (const std::exception& e) {
      msg = e.what();
    }
    if (!msg.empty() && ::write(fd[1], msg.data(), msg.size()) < 0) ::_exit(1);
    ::_exit(0);
  }
  ::close(fd[1]);
  std::string msg;
  char buf[512];
  for (ssize_t n; (n = ::read(fd[0], buf, sizeof buf)) > 0;) msg.append(buf, static_cast<std::size_t>(n));
  ::close(fd[0]);
  int st = 0;
  ::waitpid(pid, &st, 0);
  for (char& c : msg)
    if (c == '\n') c = ' ';
  return msg;
#endif
}

// The arguments an options file stands for (`route --config`, doc 02 §2.1): one `name = value` per line. An option
// that is also on the command line is left out, so the command line wins. Throws on a line that names no option.
std::vector<std::string> config_args(CLI::App& cmd, const std::string& path) {
  std::ifstream f(path);
  if (!f) throw std::runtime_error("cannot read the options file " + path);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  std::vector<std::string> out;
  for (const auto& e : tmk::app::tui::parse_options(text)) {
    const std::string where = path + ":" + std::to_string(e.line) + ": ";
    CLI::Option* o = e.name.empty() || e.name == "config" ? nullptr : cmd.get_option_no_throw("--" + e.name);
    if (o == nullptr) throw std::runtime_error(where + "no route option named " + e.name);
    if (o->count() > 0) continue;
    if (o->get_expected_max() != 0) {
      out.push_back("--" + e.name + "=" + e.value);
      continue;
    }
    const int t = tmk::app::tui::truth(e.value);
    if (t < 0) throw std::runtime_error(where + e.name + " is a flag, its value must be true or false");
    if (t == 1) {
      out.push_back("--" + e.name);
      continue;
    }
    // "x = false": the flag's spelling of the other sense (--x against --no-x), if it has one.
    const auto& off = o->get_fnames();
    const bool negative = std::find(off.begin(), off.end(), e.name) != off.end();
    std::string other;
    for (const auto& n : o->get_lnames())
      if ((std::find(off.begin(), off.end(), n) != off.end()) != negative) other = n;
    if (other.empty()) throw std::runtime_error(where + e.name + " = false has no meaning: the flag has no opposite, remove the line");
    out.push_back("--" + other);
  }
  return out;
}

// `tracemaker tui`: the options screen for `route`. Returns the exit code; `next` holds the arguments of the run the
// user asked for, if any.
// Starts `tracemaker route ARGS` in a process of its own (two forks: it is no child of the screen, which may end first),
// in `dir` when given, with its output going to `log`. Returns the pid of the route process, or -1.
int start_route_in_background(const std::vector<std::string>& args, const std::string& dir, const std::string& log) {
#if defined(_WIN32)
  (void)args;
  (void)dir;
  (void)log;
  return -1;
#else
  int fd[2];
  if (::pipe(fd) != 0) return -1;
  const pid_t first = ::fork();
  if (first < 0) return -1;
  if (first == 0) {
    ::close(fd[0]);
    ::setsid();
    const pid_t second = ::fork();
    if (second != 0) {
      if (::write(fd[1], &second, sizeof second) < 0) ::_exit(1);
      ::_exit(0);
    }
    ::close(fd[1]);
    if (!dir.empty() && ::chdir(dir.c_str()) != 0) ::_exit(126);
    const int in = ::open("/dev/null", O_RDONLY), lo = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (in >= 0) ::dup2(in, 0);
    if (lo >= 0) ::dup2(lo, 1), ::dup2(lo, 2);
    std::vector<std::string> all{"tracemaker", "route"};
    all.insert(all.end(), args.begin(), args.end());
    std::vector<char*> av;
    for (auto& a : all) av.push_back(a.data());
    av.push_back(nullptr);
    const std::string self = tmk::platform::executable_path().string();
    ::execv(self.empty() ? "/proc/self/exe" : self.c_str(), av.data());
    ::_exit(127);
  }
  ::close(fd[1]);
  pid_t pid = -1;
  if (::read(fd[0], &pid, sizeof pid) != sizeof pid) pid = -1;
  ::close(fd[0]);
  int st = 0;
  ::waitpid(first, &st, 0);
  return static_cast<int>(pid);
#endif
}

int cmd_tui(CLI::App& app, CLI::App& route, const std::string& board, const std::string& out, const std::string& config,
            const std::string& keys, bool scripted, bool start_on_jobs, std::vector<std::string>& next) {
  namespace tui = tmk::app::tui;
  tui::Model m("tracemaker route", tui_fields(route), [&](const std::vector<std::string>& args) {
    std::vector<std::string> all{"route"};
    all.insert(all.end(), args.begin(), args.end());
    return cli_check(app, all);
  });
  // Three places keep options, the higher over the lower: the user's (global), the board's folder (project) and a file
  // named with --config. Reading them here only fills the screen; `route` takes a file only when it is named, so a
  // run never depends on a file it did not announce (the screen shows the whole command that stands for the choices).
  namespace fs = std::filesystem;
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  const char* home = std::getenv("HOME");
  std::string global_path;
  if (xdg && *xdg)
    global_path = (fs::path(xdg) / "tracemaker" / "route.conf").string();
  else if (home && *home)
    global_path = (fs::path(home) / ".config" / "tracemaker" / "route.conf").string();
  const fs::path board_dir = board.empty() ? fs::path() : fs::path(board).parent_path();
  const std::string project_path = (board_dir.empty() ? fs::path("tracemaker.conf") : board_dir / "tracemaker.conf").string();
  std::string first_problem;
  auto load = [&](tui::Scope sc, const std::string& path) {
    std::ifstream f(path);
    if (!f) return false;
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    for (const std::string& p : m.load_config(text, sc)) {
      std::fprintf(stderr, "warning: %s: %s\n", path.c_str(), p.c_str());
      if (first_problem.empty()) first_problem = path + ": " + p;
    }
    return true;
  };
  if (!global_path.empty()) m.enable_scope(tui::Scope::global, global_path, load(tui::Scope::global, global_path));
  m.enable_scope(tui::Scope::project, project_path, load(tui::Scope::project, project_path));
  if (!config.empty()) {
    m.enable_scope(tui::Scope::file, config, load(tui::Scope::file, config));
    m.set_target(tui::Scope::file);
  } else {
    m.disable_scope(tui::Scope::file);
    m.set_target(tui::Scope::project);
  }
  if (!first_problem.empty()) m.set_status("cannot use a line of " + first_problem);
  if (!board.empty()) m.set("board", board);
  if (!out.empty()) m.set("--output", out);

  // Jobs (doc 02 §2.2): the live files of this user's route runs. A board given here is also matched against them, so
  // the options screen opens with the advice of its last run.
  const std::string live = tui::live_folder();
  auto load_jobs = [&](bool all) { return tui::read_jobs(live, all ? 7 * 86400.0 : 86400.0, 200); };
  if (!board.empty()) {
    std::error_code ec;
    const std::string want = fs::weakly_canonical(board, ec).string();
    for (const auto& j : load_jobs(true)) {
      if (j.state == "running" || fs::weakly_canonical(j.path(j.board()), ec).string() != want) continue;
      std::vector<std::string> lines;
      for (const auto& adv : tui::advise(j)) lines.push_back(adv.text);
      if (!lines.empty()) lines.insert(lines.begin(), "last run on this board: " + std::to_string(j.routed()) + " of " + std::to_string(j.total()) + " routed");
      m.set_advice(lines);
      break;
    }
  }

  // Keys of a scripted session go to whichever screen is showing, in order; when they run out the command is printed.
  const std::vector<int> script = tui::parse_keys(keys);
  std::size_t at = 0;
  auto drive = [&](auto& screen, auto on_save) {
    while (at < script.size()) {
      const tui::Action r = screen.press(script[at++]);
      if (r == tui::Action::save)
        on_save();
      else if (r != tui::Action::none)
        return r;
    }
    return tui::Action::print;
  };
  tui::Action a = start_on_jobs ? tui::Action::jobs : tui::Action::options;
  std::string jobs_status;
  for (;;) {
    if (a == tui::Action::jobs) {
      tui::JobsModel jm(load_jobs);
      if (!jobs_status.empty()) jm.set_status(jobs_status);
      a = scripted ? drive(jm, [] {}) : tui::run_terminal(jm);
      if (scripted && a == tui::Action::print) {  // the jobs screen has no command of its own: show what it shows
        for (const auto& l : jm.render(40, 120)) std::printf("%s\n", l.text.c_str());
        return 0;
      }
      if (a == tui::Action::edit) {
        const tui::Job* j = jm.selected();
        std::string cfg;
        for (const std::string& p : m.load_args(j->argv, &cfg)) std::fprintf(stderr, "warning: job %d: %s\n", j->pid, p.c_str());
        m.set_workdir(j->cwd);
        std::string status = "options of job " + std::to_string(j->pid) + ", run in its folder";
        if (!cfg.empty()) {  // its --config file: shown in the file scope, as the screen shows a --config file
          const std::string cp = j->path(cfg);
          m.enable_scope(tui::Scope::file, cp, load(tui::Scope::file, cp));
          status += "; also " + cp;
        }
        std::vector<std::string> lines;
        for (const auto& adv : tui::advise(*j)) lines.push_back(adv.text);
        if (const tui::Advice* c = jm.chosen()) {
          for (const auto& [sp, v] : c->set) m.set_run(sp, v);
          for (const auto& sp : c->unset) m.set_run(sp, "-");
          status = "applied: " + c->text + " (in this run; s saves to a scope)";
        }
        m.set_advice(lines);
        m.set_status(status);
      }
      if (a == tui::Action::edit || a == tui::Action::options) {
        a = tui::Action::options;
        continue;
      }
      break;  // quit
    }
    a = scripted ? drive(m, [&] { tui::save_options(m); }) : tui::run_terminal(m);
    if (a == tui::Action::jobs) continue;
    if (a == tui::Action::background) {
      const std::string dir = m.workdir();
      std::string output;
      for (const auto& f : m.fields())
        if (f.arg == "--output") output = f.value;
      const std::string log = (output.empty() ? std::string("tracemaker-route") : output) + ".log";
      const int pid = start_route_in_background(m.args(), dir, log);
      jobs_status = pid > 0 ? "started route as pid " + std::to_string(pid) + ", its output in " + (dir.empty() ? log : (fs::path(dir) / log).string())
                            : std::string("cannot start the route process");
      std::fprintf(stderr, "%s\n%s\n", m.command_line().c_str(), jobs_status.c_str());
      a = tui::Action::jobs;
      continue;
    }
    break;
  }
  if (scripted && !m.status().empty()) std::fprintf(stderr, "%s\n", m.status().c_str());
  if (a == tui::Action::print) {
    std::printf("%s\n", m.command_line().c_str());
  } else if (a == tui::Action::run) {
    std::fprintf(stderr, "%s\n", m.command_line().c_str());
    next = m.args();
    next.insert(next.begin(), "route");
    if (!m.workdir().empty()) {
      std::error_code ec;
      std::filesystem::current_path(m.workdir(), ec);
      if (ec) throw std::runtime_error("cannot enter " + m.workdir());
    }
  }
  return 0;
}

// Simple Route JSON problem -> KiCad board, project and (if needed) custom rules next to each other (doc 08 §9).
int cmd_srj_import(const std::string& in, const std::string& out, double clearance_mm, double hole_to_hole_mm, const std::string& json_out, double margin_mm = 0, bool unpointed = false) {
  namespace fs = std::filesystem;
  const auto problem = tmk::io::read_srj_file(in);
  tmk::io::SrjImportOptions opt;
  if (clearance_mm >= 0) opt.clearance = tmk::mm_to_nm(clearance_mm);
  if (hole_to_hole_mm >= 0) opt.hole_to_hole = tmk::mm_to_nm(hole_to_hole_mm);
  opt.outline_margin = tmk::mm_to_nm(margin_mm);
  opt.unpointed_keepout = unpointed;
  const auto files = tmk::io::srj_to_kicad(problem, opt);
  auto write = [](const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary);
    f << text;
    if (!f) throw std::runtime_error("cannot write " + p.string());
  };
  write(out, files.pcb);
  write(fs::path(out).replace_extension(".kicad_pro"), files.pro);
  // A rule file left by an earlier import must not judge this board.
  const fs::path dru = fs::path(out).replace_extension(".kicad_dru");
  if (!files.dru.empty()) write(dru, files.dru);
  else fs::remove(dru);
  std::printf("%s: %d layers, %d nets, %d pads, %d connections; clearance %.3f mm, track %.3f mm, via %.3f/%.3f mm\n", out.c_str(),
              problem.layer_count, files.nets, files.pads, files.srj_pairs, tmk::nm_to_mm(files.clearance), tmk::nm_to_mm(files.track_width),
              tmk::nm_to_mm(files.via_diameter), tmk::nm_to_mm(files.via_drill));
  for (const auto& w : files.warnings) std::printf("  warning: %s\n", w.c_str());
  if (!json_out.empty()) {
    nlohmann::json j = {{"layers", problem.layer_count}, {"nets", files.nets}, {"pads", files.pads}, {"terminal_pads", files.terminal_pads},
                        {"srj_connections", problem.connections.size()}, {"srj_pairs", files.srj_pairs}, {"board_pairs", files.board_pairs},
                        {"clearance_mm", tmk::nm_to_mm(files.clearance)}, {"hole_to_hole_mm", tmk::nm_to_mm(files.hole_to_hole)}, {"track_width_mm", tmk::nm_to_mm(files.track_width)},
                        {"via_diameter_mm", tmk::nm_to_mm(files.via_diameter)}, {"via_drill_mm", tmk::nm_to_mm(files.via_drill)},
                        {"allow_blind_buried_vias", problem.rules.blind_buried_vias}, {"allow_via_in_pad", problem.rules.via_in_pad},
                        {"custom_rules", !files.dru.empty()}, {"warnings", files.warnings}};
    std::ofstream(json_out) << j.dump(1) << "\n";
  }
  return 0;
}

// Routed board -> the problem's SRJ with `traces` (doc 08 §9). Exit code 3 when a connection has no copper path,
// like `route` with unrouted connections.
int cmd_srj_export(const std::string& board, const std::string& problem, const std::string& out, const std::string& json_out) {
  std::ifstream f(problem, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open " + problem);
  const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  const auto lb = tmk::io::read_board_file(board);
  const auto res = tmk::io::srj_export(text, lb.board);
  std::ofstream o(out, std::ios::binary);
  o << res.json;
  if (!o) throw std::runtime_error("cannot write " + out);
  std::printf("%s: %d/%d connections routed, %d traces (%d of copper on no connection path), %d vias\n", out.c_str(), res.routed, res.connections,
              res.traces + res.extra_traces, res.extra_traces, res.vias);
  for (const auto& n : res.unrouted) std::printf("  unrouted: %s\n", n.c_str());
  for (const auto& w : res.warnings) std::printf("  warning: %s\n", w.c_str());
  if (!json_out.empty()) {
    nlohmann::json j = {{"connections", res.connections}, {"routed", res.routed}, {"unrouted", res.unrouted}, {"traces", res.traces},
                        {"extra_traces", res.extra_traces}, {"vias", res.vias}, {"warnings", res.warnings}};
    std::ofstream(json_out) << j.dump(1) << "\n";
  }
  return res.routed == res.connections ? 0 : 3;
}

}  // namespace

static int run_main(int argc, char** argv) {
  CLI::App app{"TraceMaker: placement-aware PCB autorouter for KiCad"};
  app.require_subcommand(1);
  auto* version = app.add_subcommand("version", "Print the version");
  auto* gpu_info = app.add_subcommand("gpu-info", "List GPU devices and their available memory budget");

  auto* inspect = app.add_subcommand("inspect", "Read a .kicad_pcb and print a summary");
  std::string inspect_path, inspect_json;
  inspect->add_option("board", inspect_path, "Board file")->required()->check(CLI::ExistingFile);
  inspect->add_option("--json", inspect_json, "Also write the board as JSON (KiCad truth schema)");

  auto* crules_cmd = app.add_subcommand("rules", "Detect component categories and report the component-aware layout rules (doc 15)");
  std::string cr_path, cr_json, cr_dru, cr_cat, cr_roles_from, cr_override, cr_parts, cr_mode = "soft";
  crules_cmd->add_option("board", cr_path, "Board file")->required()->check(CLI::ExistingFile);
  crules_cmd->add_option("--json", cr_json, "Write the full report (every rule of every instance) as JSON");
  crules_cmd->add_option("--mode", cr_mode, "Which statuses to report: report (check only), soft (as placement would apply them), on (with keep-outs)")
      ->check(CLI::IsMember({"report", "soft", "on"}));
  crules_cmd->add_option("--dru", cr_dru, "Write the generated custom rules (sidecar .kicad_dru) to this file");
  crules_cmd->add_option("--roles-from", cr_roles_from, "Detect and bind roles on this version of the board (e.g. the placement input), measure on the given one");
  crules_cmd->add_option("--catalogue", cr_cat, "Catalogue JSON to use instead of the built-in one (scripts/crules_catalogue.py output)");
  crules_cmd->add_option("--rules-override", cr_override,
                         "User override file (JSON, doc 15 §6.3): disable rules, assert/deny categories, set parameters")
      ->check(CLI::ExistingFile);
  crules_cmd->add_option("--parts-library", cr_parts,
                         "Part library JSON to use instead of the built-in KiCad common-parts library (scripts/parts_library.py output)")
      ->check(CLI::ExistingFile);

  auto* parts_cmd = app.add_subcommand("parts", "Inspect the built-in KiCad common-parts library or match parts and datasheet limits on a board");
  std::string pt_board, pt_show, pt_json, pt_lib;
  parts_cmd->add_option("board", pt_board, "Optional board file to match against the part library")->check(CLI::ExistingFile);
  parts_cmd->add_option("--show", pt_show, "Show full KiCad pinout, keep-outs and datasheet limits for one part ID (e.g. ESP32-WROOM-32)");
  parts_cmd->add_option("--json", pt_json, "Write the library or board matches as JSON");
  parts_cmd->add_option("--parts-library", pt_lib, "Part library JSON to use instead of the built-in one")->check(CLI::ExistingFile);

  auto* selftest = app.add_subcommand("selftest-edit", "Apply a fixed set of edits (for integration tests)");
  selftest->group("");  // hidden
  std::string st_in, st_out;
  selftest->add_option("in", st_in)->required();
  selftest->add_option("out", st_out)->required();

  auto* rt = app.add_subcommand("check-roundtrip", "Parse and re-write boards; report any that do not round-trip byte for byte");
  rt->group("");
  std::vector<std::string> rt_files;
  rt->add_option("boards", rt_files)->required();

  auto* drc = app.add_subcommand("drc", "Check a board against its KiCad design rules");
  std::string drc_path, drc_json;
  double drc_eps_um = 0.5;
  drc->add_option("board", drc_path)->required()->check(CLI::ExistingFile);
  drc->add_option("--json", drc_json, "Write the report as JSON (kicad-cli layout)");
  drc->add_option("--epsilon-um", drc_eps_um, "Tolerance below the required clearance, micrometres");
  bool drc_linear_zones = false;
  drc->add_flag("--linear-zones", drc_linear_zones, "Reference path: test items against every edge of a zone fill")->group("");
  bool drc_refill = false;
  drc->add_flag("--refill-zones", drc_refill, "Refill zones for the current copper before checking (not written)");

  auto* pert = app.add_subcommand("selftest-perturb", "Add random tracks/vias and footprint moves (DRC parity fuzzing)");
  pert->group("");
  std::string pin, pout;
  std::uint64_t pseed = 1;
  int ptracks = 30, pvias = 20, pmoves = 5;
  pert->add_option("in", pin)->required();
  pert->add_option("out", pout)->required();
  pert->add_option("--seed", pseed);
  pert->add_option("--tracks", ptracks);
  pert->add_option("--vias", pvias);
  pert->add_option("--moves", pmoves);

  auto* brk = app.add_subcommand("selftest-defects", "Inject one kind of defect into a routed board (broken-board DRC parity)");
  brk->group("");
  std::string bk_in, bk_out, bk_manifest, bk_kind;
  std::uint64_t bk_seed = 1;
  int bk_count = 3;
  brk->add_option("in", bk_in)->required()->check(CLI::ExistingFile);
  brk->add_option("out", bk_out)->required();
  brk->add_option("--kind", bk_kind)->required()->check(CLI::IsMember(tmk::app::defect_kinds()));
  brk->add_option("--seed", bk_seed);
  brk->add_option("--count", bk_count);
  brk->add_option("--manifest", bk_manifest, "Write the injected defects as JSON");

  auto* route = app.add_subcommand("route", "Route all unrouted connections of a board");
  std::string r_in, r_out, r_json;
  tmk::route::RouterOptions ropt;
  double r_pitch_um = 0;
  route->add_option("board", r_in, "Board file (.kicad_pcb)")->required()->check(CLI::ExistingFile);
  std::string r_config;
  route->add_option("--config", r_config, "Read options from a file of `name = value` lines, as `tracemaker tui` saves them; options on the command line win")
      ->check(CLI::ExistingFile);
  route->add_option("-o,--output", r_out, "Output .kicad_pcb")->required();
  route->add_option("--time", ropt.time_limit_s, "Time limit, seconds (safety net; results then depend on machine speed)");
  route->add_option("--work", ropt.work_budget,
                    "Deterministic work budget in search expansions per router (e.g. 50000000); with the default portfolio every "
                    "variant gets the whole budget, so a run does up to --variants times this work");
  route->add_option("--pitch-um", r_pitch_um, "Lattice pitch in micrometres (default: automatic)");
  route->add_option("--pitch-scale", ropt.pitch_scale_all, "Experiment: multiply the automatic lattice pitch by this on every board and variant")
      ->check(CLI::Range(0.1, 4.0))
      ->group("");
  std::string r_guide;
  route->add_option("--guide", r_guide, "Preferred paths per connection (JSON, Simple Route JSON coordinates in mm; doc 16 F1)")->group("");
  route->add_option("--guide-pen", ropt.guide_pen, "Guide: pitches per lattice step off the guide")->group("");
  route->add_option("--guide-radius", ropt.guide_radius, "Guide: pitches around the guide that count as on it")->group("");
  route->add_option("--via-cost-mm", ropt.via_cost_mm, "Cost of a via as equivalent track length");
  route->add_option("--order", ropt.order, "Connection order: 0 shortest first, 1 longest first, 2 jittered, 3 deep package pins first, 4 most crossings first")->group("");
  route->add_option("--order-all", ropt.order_all, "Portfolio: use this connection order (as --order) in every variant, not each variant's own")->group("");
  route->add_option("--seed", ropt.seed);
  route->add_flag("!--no-strict-first", ropt.strict_first, "Negotiate from the first pass (no strict-only pass)")->group("");
  route->add_option("--polish", ropt.polish_fraction, "Reserve this share of the budget (0-0.9) to rebuild the open connections of the best state")->group("");
  route->add_option("--polish-trials", ropt.polish_trials, "Polish: seeded orders tried per open connection")->group("");
  route->add_option("--lns-open", ropt.lns_open_trials, "Regional rebuild of open connections: orders tried per open connection (0 = off)")->group("");
  route->add_option("--lns-open-radius-mm", ropt.lns_open_radius_mm, "Regional rebuild: radius around the open pin")->group("");
  route->add_option("--rescue", ropt.rescue_radii_mm, "Pin rescue: comma-separated radii in mm around a pin proved boxed in (empty = off)")->delimiter(',')->group("");
  route->add_option("--rescue-orders", ropt.rescue_orders, "Pin rescue: orders tried per radius")->group("");
  route->add_option("--rescue-victims", ropt.rescue_victims, "Pin rescue: most connections lifted at one radius")->group("");
  route->add_option("--rescue-cap", ropt.rescue_cap, "Pin rescue: expansion cap per search")->group("");
  route->add_option("--rescue-per-conn", ropt.rescue_per_conn, "Pin rescue: rescues per connection per run")->group("");
  route->add_flag("--rescue-in-loop", ropt.rescue_in_loop, "Pin rescue also in the main loop, not only in the end-game retry")->group("");
  route->add_option("--endgame", ropt.endgame_frac, "End-game retry of the open connections, with this share of the budget as its own allowance (0 = off)")->group("");
  route->add_option("--endgame-cap", ropt.endgame_cap, "End-game retry: expansion cap per search")->group("");
  route->add_option("--plane-fallback-mm", ropt.plane_fallback_mm, "With --plane-informed: radius of the nearby-pad fallback for pads that cannot reach their plane")->group("");
  route->add_flag("--plane-informed,!--no-plane-informed", ropt.plane_informed, "Pad-to-plane searches: a distance lower bound and the late reachability proof")->group("");
  route->add_flag("--layer-assign", ropt.layer_assign, "Prefer per connection the layer with the fewest crossings (two-layer boards; doc 16 F2)");
  route->add_option("--layer-dir-pen", ropt.layer_dir_pen,
                    "Cost (pitches per step) of orthogonal steps against the layer's preferred direction (by default even layers horizontal, odd vertical; automatic 0.3 on breakout boards and with --layer-dir)");
  route->add_flag("--layer-dir-swap", ropt.layer_dir_swap, "Preferred directions the other way round (even layers vertical)")->group("");
  route->add_option("--package-lanes", ropt.package_lanes, "Lanes under a ball-grid package: extra cost (pitches per step) of a long connection's track off the ball rows and columns on the far layer (0 = off)")->group("");
  route->add_option("--package-lanes-mm", ropt.package_lanes_mm, "Lanes under a ball-grid package: only for connections at least this long (mm)")->group("");
  route->add_option("--package-pen", ropt.package_pen, "Extra cost (pitches per step) of tracks on the pad layer inside a ball-grid package: escapes take a via early")->group("");
  route->add_flag("--crowded-source", ropt.crowded_source,
                  "Every strict search starts from the end with more copper and pads of other nets near it, a boxed-in pin is proved at once (doc 05 §55; the portfolio does so in four of its eight variants by default)");
  route->add_flag("!--no-crowded-portfolio", ropt.crowded_portfolio, "The portfolio's variants search from the first end of each connection, as before D143")->group("");
  route->add_flag("--layer-assign-angle", ropt.layer_assign_angle, "Layer preference per connection by chord direction (two-layer boards)")->group("");
  route->add_option("--layer-assign-pen", ropt.layer_assign_pen, "Layer assignment: pitches per lattice step on the other layer")->group("");
  route->add_option("--history-weight", ropt.history_weight, "Negotiation: pitches of cost per recorded conflict on a cell (default 2)")->group("");
  route->add_option("--txn", ropt.txn, "Negotiation as transactions: a route that rips others stays only if they can be re-routed (1 = ties kept, 2 = strict gain)")->group("");
  route->add_option("--txn-temp", ropt.txn_temp, "With --txn: annealing temperature; a route losing k connections net is kept with probability exp(-k/T) (0 = never)")->group("");
  route->add_option("--txn-cool", ropt.txn_cool, "With --txn-temp: 1 = the temperature falls linearly to zero over the budget")->group("");
  route->add_option("--stall-passes", ropt.stall_passes, "Restart after this many negotiation passes without a new best (0 = only when the passes end)")->group("");
  route->add_option("--txn-cap", ropt.txn_cap, "With --txn: expansion cap of each victim's re-route search (0 = none)")->group("");
  route->add_option("--txn-depth", ropt.txn_depth, "With --txn: nested transaction depth for victims that cannot be re-routed strictly")->group("");
  route->add_option("--txn-nested", ropt.txn_nested, "With --txn-depth: nested transactions allowed per top-level one")->group("");
  route->add_option("--field-cache-mb", ropt.field_cache_mb, "Keep cost-to-go fields (MB per router) and reuse them when all inputs are identical (same results, less time)")->group("");
  route->add_option("--flood-work-pct", ropt.flood_work_pct, "Percent of an expansion that a reachability-flood cell counts against --work (default 100)")->group("");
  route->add_option("--field-prefill", ropt.field_prefill, "1: fill the fixed-copper cache of a net class for the whole board before its first cost-to-go field (stronger heuristic, fields cacheable)")->group("");
  route->add_option("--tidy", ropt.tidy, "Every N passes with open connections, re-route each routed connection alone and keep it if shorter (0 = off)")->group("");
  route->add_option("--txn-orders", ropt.txn_orders, "With --txn: orders tried for re-routing a route's victims")->group("");
  route->add_option("--breakout-profile", ropt.breakout_profile, "1 (default): a breakout board also gets reach-check 2, flood weight 25 %, field prefill and cache; 0: only the layer-direction and package penalties")->group("");
  route->add_option("--rounds", ropt.rounds, "Portfolio: split the work budget into this many rounds; each round every variant continues from the best state of the last")->group("");
  route->add_option("--breakout-portfolio", ropt.breakout_portfolio, "1 (default): a ball-grid breakout board gets the breakout portfolio with --variants > 1; 0: the designed variants")->group("");
  std::string r_warm_pcb;
  route->add_option("--legalize-subdivide", ropt.legalize_subdivide_mm, "With --legalize or --relax: cut route tracks into pieces of at most this length (mm) so a long track can bend where its neighbours are too close, not only move as a whole; straight pieces are merged again (default 0 = off)")->group("");
  route->add_flag("--ramp-cut-prune", ropt.cut_prune, "Legalisation: first drop the saved routes the cut test proves cannot be legalised: vias with no room, enough wires through over-full cuts between pads (doc 05 §67)")->group("");
  route->add_flag("--legalize", ropt.legalize, "Warm start: move the vertices of the saved routes until the clearances hold (gridless compaction), then keep what is legal")->group("");
  route->add_option("--warm-pcb", r_warm_pcb, "Start from the tracks and vias of this routed board (e.g. a relaxed-clearance solution after legalisation); what is not legal under the input's rules is dropped and routed again")->group("");
  route->add_option("--state-out", ropt.state_out, "Portfolio: write the best routes after every round to this file so the run can be resumed")->group("");
  route->add_option("--state-in", ropt.state_in, "Portfolio: resume from the routes in this file (written by --state-out)")->group("");
  route->add_option("--island-slack", ropt.island_slack, "Portfolio rounds: a variant continues from its own final state if it routes at least best-slack connections (>= 0 turns islands on)")->group("");
  route->add_flag("--relax", ropt.relax, "Portfolio: route under 60 % and 80 % of the clearance first, legalise (move vertices off the lattice) up to the real rules, repeat on stalls; until complete, in rounds of --round-work (20 M default, up to --rounds 200): --work does not limit it, --time does");
  route->add_flag("--relax-late", ropt.relax_late, "With --relax: begin under the real rules and relax only when those stall (fresh start from the loosest stage)");
  route->add_option("--ramp-from", ropt.ramp_from_mm, "Portfolio: clearance continuation, start at this clearance (mm) and raise it stage by stage to the board's, warm-starting each stage")->group("");
  route->add_option("--ramp-step", ropt.ramp_step_mm, "Clearance added per ramp stage (mm)")->group("");
  route->add_option("--ramp-cycle", ropt.ramp_cycle, "Ramp: after --ramp-stall rounds without gain under the board's rules, go back this many stages and climb again")->group("");
  route->add_flag("--ramp-vias-fixed", ropt.ramp_via_fixed, "Ramp/relax: a new via keeps the board's clearance to fixed copper (pads, the board's own copper); to routed tracks the lowered one (doc 20 §2.6)")->group("");
  route->add_flag("--ramp-vias-real", ropt.ramp_via_real, "Ramp/relax: lowered clearances apply to tracks only; vias keep the board's clearance to everything")->group("");
  route->add_flag("--ramp-late", ropt.ramp_late, "Ramp: begin under the board's rules and climb from the ramp only after --ramp-stall rounds without gain (with --ramp-cycle)")->group("");
  route->add_option("--ramp-fresh", ropt.ramp_fresh, "Ramp: every n-th breathing cycle starts afresh from the loosest stage instead of from the best state")->group("");
  route->add_option("--ramp-stall", ropt.ramp_stall, "Ramp: rounds without gain at the final stage before going back")->group("");
  route->add_option("--ramp-rounds", ropt.ramp_rounds, "Ramp: rounds in a row without gain before the next stage (a stage also ends when complete)")->group("");
  route->add_flag("--state-recheck", ropt.state_recheck, "With --state-in: keep only the saved routes that are legal under this board's rules")->group("");
  route->add_option("--round-work", ropt.round_work, "Portfolio rounds of this work each (not split), repeated until the board is complete, --rounds is reached or --time is used; each round reseeds the variants")->group("");
  route->add_option("--max-victims", ropt.max_victims, "Negotiation: connections one route may rip at once (0 = no limit)")->group("");
  route->add_option("--max-rips", ropt.max_rips_per_connection, "Rip-ups allowed per connection")->group("");
  route->add_option("--max-passes", ropt.max_passes, "Passes over still-unrouted connections")->group("");
  route->add_option("--max-restarts", ropt.max_restarts, "Full restarts when negotiation stalls")->group("");
  route->add_option("--soft-growth", ropt.soft_growth, "Crossing cost growth per negotiation pass (fraction of --soft-cost-mm)")->group("");
  route->add_option("--soft-cost-mm", ropt.soft_cost_mm, "Base cost of crossing another net's copper in negotiation")->group("");
  route->add_option("--soft-attempts", ropt.soft_attempts, "Window sizes tried by negotiated searches (1-4)")->group("");
  route->add_flag("--via-shove", ropt.via_shove, "A boxed-in connection moves nearby vias of other nets a little (with the tracks that end at them), checked exactly, and tries again; put back unless it then routes")->group("");
  route->add_option("--via-shove-mm", ropt.via_shove_mm, "Via shove: vias within this distance of the stuck pads (mm)")->group("");
  route->add_option("--via-shove-step", ropt.via_shove_step_mm, "Via shove: ring spacing of the positions tried (mm)")->group("");
  route->add_option("--via-shove-rings", ropt.via_shove_rings, "Via shove: rings of 16 positions")->group("");
  route->add_option("--via-shove-share", ropt.via_shove_share, "Via shove: stop once it has spent this share of the work budget")->group("");
  route->add_option("--via-shove-trials", ropt.via_shove_trials, "Via shove: routing attempts per stuck connection")->group("");
  route->add_flag("--via-retry", ropt.via_retry, "A search that stopped at its expansion cap is searched again at once, strictly, with cheap vias and its busiest layer dearer (D153)")->group("");
  route->add_flag("--escape-all", ropt.escape_all, "Escape plan in every portfolio variant (by default in two of the designed eight)")->group("");
  route->add_option("--pin-via-pen", ropt.pin_via_pen_mm, "Extra cost (mm of track) of a via in another net's dense-package pin fan-out region; 0 = off")->group("");
  route->add_option("--pin-via-mm", ropt.pin_via_mm, "Fan-out region for --pin-via-pen: this far past the pin's copper (mm)")->group("");
  route->add_flag("--window-escalate", ropt.window_escalate, "A search stopped by the edge of its last window gets one whole-board window")->group("");
  route->add_flag("--pass-bound", ropt.pass_bound, "A negotiation pass routes only the connections queued at its start; connections it rips wait for the next pass (at its higher crossing cost)")->group("");
  route->add_option("--neg-strict-cap", ropt.neg_strict_cap, "Expansion limit of the strict searches in negotiation passes (0 = the usual limit)")->group("");
  route->add_option("--long-weight", ropt.long_weight, "Weighted A* factor for negotiated searches of long connections (see --long-weight-mm); 0 = off")->group("");
  route->add_option("--long-weight-mm", ropt.long_weight_mm, "Connections at least this long (mm) get --long-weight")->group("");
  route->add_option("--heuristic-weight", ropt.heuristic_weight, "Weighted A* factor (1.0 = optimal searches)");
  route->add_flag("!--no-rip-up", ropt.rip_up, "Disable negotiated rip-up and reroute");
  route->add_flag("--micro-vias", ropt.micro_vias, "Use micro vias (outer layer to the next) where a through via is blocked (only on boards that allow them)");
  route->add_flag("--blind-vias", ropt.blind_vias, "Use blind/buried vias where a through via is blocked (only on boards that allow them)");
  route->add_flag("--diff-pairs", ropt.diff_pairs, "Route differential pairs (KiCad P/N or +/- names) as coupled pairs first (doc 05 §15)");
  route->add_option("--pair-share", ropt.pair_share, "Coupled pair searches stop after this share of the work budget (else of --time); the pairs left are routed as single connections (0 = no limit)")->check(CLI::Range(0.0, 1.0));
  double r_pair_skew_mm = 0;
  route->add_flag("--pair-twists,!--no-pair-twists", ropt.pair_twists, "Coupled pairs may swap sides at a layer change, for pairs whose pin order is mirrored between the ends (default on; only with pair routing)");
  route->add_option("--pair-skew-mm", r_pair_skew_mm, "Intra-pair skew limit for coupled pairs: meanders on the shorter half (0 = custom skew rules only)");
  double r_pair_leg_mm = 2.5;
  route->add_option("--pair-leg-mm", r_pair_leg_mm, "Coupled pairs: longest reach of the uncoupled legs from the pads to the coupled section (default 2.5)")
      ->check(CLI::Range(0.6, 50.0));
  route->add_flag("--protect-coupled", ropt.protect_coupled, "Coupled pairs: negotiation never rips a half of a coupled pair (the route that would fails instead)");
  route->add_option("--recouple-work", ropt.recouple_work, "Coupled pairs: work units the clean-up re-coupling of split pairs may spend past the budget (default 2000000, 0 = none)")
      ->check(CLI::NonNegativeNumber);
  double r_pair_retry_leg_mm = 0;
  route->add_option("--pair-retry-leg-mm", r_pair_retry_leg_mm,
                    "Coupled pairs: a pair that finds no coupled path is tried again with legs of up to this reach and pad exits (0 = no retry)")
      ->check(CLI::Range(0.0, 50.0));
  route->add_flag("--pair-pad-exits", ropt.pair_pad_exits, "Coupled pairs: legs may leave an end pad straight out in any of 8 directions before turning to the pair");
  std::string r_router_mode;
  route->add_option("--router-mode", r_router_mode,
                    "Routing strategy: astar (default), global (coarse corridors), global-confine (corridor-confined first pass), or global-congestion (tile congestion map)")
      ->check(CLI::IsMember({"astar", "global", "global-confine", "global-congestion"}));
  route->add_flag("--global", ropt.global_route, "Global routing first: detailed search follows coarse corridors");
  route->add_flag("--global-confine", ropt.global_confine, "With --global: confine each connection's first search to its corridor (experimental)")->group("");
  route->add_flag("--global-corridor-only", ropt.global_strict_corridor_only, "With --global-confine: a corridor failure goes straight to negotiation (experimental)")->group("");
  route->add_option("--max-expansions", ropt.max_expansions, "Search expansions per attempt")->group("");
  route->add_flag("!--no-optimize", ropt.optimize, "Skip the post-routing clean-up pass (fewer vias, shorter tracks)");
  route->add_flag("--plan-gap,!--no-plan-gap", ropt.plan_gap, "Plan connections by copper-to-copper distance between pads rather than centre to centre (default on)");
  route->add_flag("--global-congestion", ropt.global_congestion, "Global plan as a congestion map: through traffic pays in tiles the plan fills (experimental)")->group("");
  route->add_option("--global-congestion-from", ropt.global_congestion_from, "Congestion threshold, eighths of tile capacity")->group("");
  route->add_option("--global-congestion-pen", ropt.global_congestion_pen, "Congestion cost, pitches per step per eighth above the threshold")->group("");
  route->add_flag("--escape-plan,!--no-escape-plan", ropt.escape_plan, "Reserve escape corridors for the pins of dense packages (QFP, BGA) before routing");
  route->add_option("--escape-length", ropt.escape_length_mm, "Escape plan: perimeter corridors run this far (mm) past the package edge, as far as no fixed copper is in the way (default 2): bundles of parallel straight escapes")->group("");
  route->add_option("--fanout-heads", ropt.fanout_heads_mm, "Before routing, each perimeter pin of a dense four-sided package gets the first part of its route, this far (mm) past the package: straight, or in staggered 45-degree bundles toward the destinations, whichever a side has room for; fixed copper of the pin's net during routing, not written out (0 = off)")->group("");
  route->add_option("--fanout-heads-min-pins", ropt.fanout_heads_min_pins, "With --fanout-heads: perimeter pins a package needs (default 32)")->group("");
  route->add_flag("--fanout-hold", ropt.fanout_hold, "Escape plan: through the strict first pass, each open pin's straight corridor is held by a placeholder track of its net, so other nets route round it; released once the pin is routed and before negotiation")->group("");
  route->add_flag("--escape-stubs", ropt.escape_stubs, "Escape plan: a pin offers the end of its straight corridor (see --escape-length) as a start point, one exact off-lattice segment at a discount: parallel escapes at the pad pitch")->group("");
  route->add_flag("--soft-pad-masks", ropt.soft_pad_masks, "Pad solder-mask openings do not keep other nets' tracks and vias out; KiCad reports solder_mask_bridge where one lies in an opening (judgement; --fit-rules-from turns it on when the reference does it; doc 20 §2.13)");
  route->add_flag("--soft-mask-graphics", ropt.soft_mask_graphics, "Solder-mask openings drawn as footprint graphics (solder jumpers, a MEMS microphone's pad group) do not keep tracks and vias out; KiCad flags what then lies in them (judgement)")->group("");
  route->add_flag("--soft-copper-graphics", ropt.soft_copper_graphics, "Board copper graphics (polygons on a copper layer, e.g. an EasyEDA import's pours) take the net of the one net whose pads, tracks or vias they touch: that net may touch them, no other (default: net-less copper nothing may touch)");
  route->add_flag("--via-drops", ropt.via_drops, "Pins of dense packages may drop to a via a little way out, off the lattice, then go on on the other layer (short pin-to-via drops)")->group("");
  route->add_flag("--bundle-escape", ropt.bundle_escape, "Bundle (river) escapes: the connections that leave one side of a dense package for one side of another part are placed first as a block of parallel straight lanes in pin order, peeling off at their pads; the router may not rip the lanes (doc 05 section 50)")->group("");
  route->add_flag("--package-tunnels", ropt.package_tunnels, "A connection between two perimeter pins of one dense package on one net gets a stub and a via at each pin and its run on the other layer between them (the core rail's tunnel under the package), placed before the search (doc 05 section 52)")->group("");
  route->add_flag("--supply-first", ropt.supply_first, "Route first, and protect from ripping, the nets with two or more perimeter pins on one dense package and no pour (supply and core nets)(doc 05 section 51)")->group("");
  route->add_option("--bundle-min", ropt.bundle_min_lanes, "With --bundle-escape: connections needed in a group to form a bundle (default 3)")->group("");
  route->add_option("--escape-via-keep", ropt.escape_via_keep_mm, "Escape plan: no other net's via where its copper would cover an open pin's corridor, this far (mm) past the pad edge (0 = off)")->group("");
  route->add_flag("--escape-persist", ropt.escape_persist, "Escape plan: a ripped-up connection gets its pins' corridors back, and a corridor is kept while the net has other open connections at that package")->group("");
  route->add_flag("--radial-supply", ropt.radial_supply, "Spanning tree: a net with 3+ pins on one dense package gets no edge between two of those pins (each goes to a capacitor or via: radial supply pins)")->group("");
  route->add_option("--radial-penalty", ropt.radial_penalty_mm, "With --radial-supply: what such an edge costs in the spanning tree (mm, default 10)")->group("");
  route->add_flag("--escape-second-ring", ropt.escape_second_ring, "Escape plan: second-ring balls between two outer balls (else dog-bone vias)")->group("");
  route->add_flag("--escape-flow", ropt.escape_flow,
                  "Escape plan v2: min-cost-flow channel and layer assignment for deep BGA arrays (implies --escape-plan; experimental)");
  bool r_reroute = false;
  route->add_flag("--reroute", r_reroute, "Remove every unlocked track and via first and route the whole board again");
  route->add_flag("--fine-variant,!--no-fine-variant", ropt.fine_variant, "Portfolio: one variant routes small boards at half the lattice pitch (default on)")->group("");
  route->add_flag("--halving", ropt.halving, "With more --variants than --threads: successive halving over all the variants instead of running only the first ones; not with --relax, rounds or a warm start (including the relax rescue), which then run all the variants");
  route->add_flag("--cut-report", ropt.cut_report, "Report straight lines across the board that more nets must cross than tracks fit (proof that the placement cannot be routed)");
  route->add_flag("--escape-report", ropt.escape_report, "Report the pins of deep BGA arrays per ring and how many were connected");
  route->add_flag("!--fast-bends", ropt.bend_states, "Approximate bend costs (1 state per lattice point instead of 9)");
  bool r_nogpu = false;
  route->add_flag("--no-gpu", r_nogpu, "Compute cost-to-go fields on the CPU instead of the GPU (same results)");
  route->add_option("--gpu-field-min-cells", ropt.gpu_field_min_cells, "Fields with fewer lattice cells than this are computed on the CPU (same results)")->group("");
  route->add_flag("--reach-verify", ropt.reach_verify, "Test: check every unreachable verdict with the full A*")->group("");
  route->add_option("--reach-check", ropt.reach_check, "Reachability check before strict searches: 0 off, 1 likely failures, 2 all")->group("");
  route->add_option("--reach-after", ropt.reach_after, "Late reachability proof: a strict search open after this many expansions floods from both ends (0 off; default 100000)")->group("");
  route->add_option("--reach-after-cap", ropt.reach_after_cap, "Flood cells a late reachability proof may visit before the search goes on (0 no cap; default 10000)")->group("");
  route->add_option("--field-after", ropt.field_after, "Build the cost-to-go field only once a search has expanded this many states (0: before it starts)")->group("");
  route->add_flag("--tie-deep,!--no-tie-deep", ropt.tie_deep, "A* ties on cost go to the deeper state")->group("");
  route->add_flag("--soft-zones", ropt.soft_zones, "Zone fills do not block other nets (refill the zones afterwards); unused fills become plane targets");
  bool r_no_repair = false;
  route->add_flag("--no-refill-repair", r_no_repair, "With --soft-zones: only count what the zone refill leaves unconnected, do not route it");
  bool r_island_repair = false;
  route->add_flag("--island-repair", r_island_repair,
                  "With --soft-zones and --repair: run the repair windows on what is still open after the refill repair (pads in pour islands), "
                  "on a time limit of their own (doc 18 §23 H5)");
  route->add_flag("--via-in-pad", ropt.via_in_pad, "Inner balls / enclosed SMD pads may take a minimum-size via in the pad (needs filled, capped vias)");
  route->add_flag("--keep-vias-off-pads", ropt.vias_off_pads, "Vias keep clear of SMD pads narrower than --vias-off-pads-below (via-in-pad excepted)");
  route->add_option("--vias-off-pads-below", ropt.vias_off_pads_below_mm, "Pad width (mm) below which --keep-vias-off-pads applies (default 2)");
  tmk::app::RouteJob r_job;
  route->add_option("--time-total", r_job.time_total_s,
                    "One time limit for the whole run, seconds: the plain run gets --rescue-share of it when the relax rescue may follow, and every "
                    "later stage (rescue passes, advisor rounds, repairs) at most what is left; without it each stage gets --time again (D186). 0 = off")
      ->check(CLI::NonNegativeNumber);
  route->add_option("--rescue-share", r_job.rescue_share, "With --time-total: the plain run's share of it when the relax rescue may follow (default 0.75)")
      ->check(CLI::Range(0.01, 1.0));
  route->add_flag("!--no-rescue", r_job.rescue,
                  "Do not route again with --relax when connections are left open (by default the rescue runs, each pass on a budget of its own, "
                  "--time and --work again, and a result is kept only if it is better; doc 05 §68, §71)");
  route->add_flag("!--no-why-open", r_job.why_open,
                  "Do not check the pins of open connections for a way out (by default each is flood-filled against the board's fixed copper, and "
                  "a pin walled in on every layer with no room for a via is reported as unconnectable as placed; doc 20 §2.4)");
  route->add_option("--only-net", r_job.only_nets,
                    "Route only the nets that match one of these patterns (KiCad wildcards such as '/I2S_*', or regular expressions; repeatable or "
                    "comma separated); the other nets are left unrouted and their copper stays (staged routing)")
      ->delimiter(',')->allow_extra_args(false);
  route->add_option("--skip-net", r_job.skip_nets,
                    "Leave the nets that match these patterns unrouted (KiCad wildcards or regular expressions; repeatable or comma separated)")
      ->delimiter(',')->allow_extra_args(false);
  route->add_option("--repair", r_job.repair,
                    "Repair windows for connections still open at the end: the unlocked copper near each is lifted (a window that grows on each "
                    "failure) and routed again; an attempt is kept only if no joined pads come apart and fewer connections are open. auto (default): "
                    "only on a board that came with unlocked tracks or vias; on: also on a board routed from nothing; off (doc 05 §75)")
      ->check(CLI::IsMember({"auto", "on", "off"}));
  route->add_option("--repair-window-mm", r_job.repair_opt.radii_mm, "Repair: window radii round each end of an open connection, tried in turn (default 1,2,4)")
      ->delimiter(',')->allow_extra_args(false);
  route->add_option("--repair-work", r_job.repair_opt.step_work, "Repair: work budget of each attempt in search expansions (default 3000000)");
  route->add_option("--repair-branches", r_job.repair_opt.max_branches, "Repair: a window that would lift more branches (the tracks and vias of one net between two pads or junctions) stops growing (default 64)");
  route->add_option("--repair-conns", r_job.repair_opt.max_conns, "Repair: open connections tried at most (default 64)");
  route->add_option("--search-mem", r_job.opt.search_mem_mb, "Memory one search may take for its state, in MB, in every variant running at once (default 4096; 0 = no limit). A search over it runs with one direction state per point (as the fast-bends variants), then in a window drawn in to fit; a connection whose two ends alone need more is left open")->check(CLI::NonNegativeNumber);
  route->add_flag("--keep-islands", r_job.keep_islands, "Keep copper that joins no pad after the run (default: a piece of a route this run left standing, with no pad on it, is taken off; KiCad reports such a piece as unconnected)");
  route->add_flag("--repair-focus", r_job.repair_opt.focus, "Repair: an attempt routes only the open connection's net and the nets it lifted copper of (default: everything that is open)");
  route->add_option("--repair-variants", r_job.repair_opt.variants, "Repair: portfolio variants run for each attempt, the best taken (default 1: one router with the run's options)")->check(CLI::Range(1, 64));
  route->add_option("--repair-select", r_job.repair_opt.select,
                    "Repair: where the copper to lift is looked for. ends (default): round the two ends of the open connection; route: along the route "
                    "the connection takes with the other nets' unlocked copper off the board (one more routing run per connection); both: route, then ends")
      ->check(CLI::IsMember({"ends", "route", "both"}));
  route->add_option("--repair-route-mm", r_job.repair_opt.route_radii_mm, "Repair, --repair-select route or both: distances from that route, tried in turn (default 0.2,1)")
      ->delimiter(',');
  route->add_option("--rescue-mode", r_job.rescue_mode,
                    "How the rescue routes again with relax: warm (from the plain run's routes), fresh (from nothing) or both (warm, then fresh "
                    "while connections are open; each pass on its own budget, kept only if better; default both; doc 05 §71)")
      ->check(CLI::IsMember({"warm", "fresh", "both"}));
  route->add_option("--no-neck-nets", ropt.no_neck_nets, "Comma-separated nets that are never narrowed below their class width nor given the small neck-down via (power nets of a rule-relaxed routing)")->delimiter(',');
  route->add_flag("--first-nets-ordered", ropt.first_nets_ordered, "Route the --first-nets in the order of the list (e.g. the pins of a package round its perimeter), not in the router's own order");
  route->add_option("--first-nets", ropt.first_nets, "Comma-separated nets routed first, also after restarts; other nets do not rip them (e.g. crystal lines)")->delimiter(',');
  route->add_option("--bus", r_job.buses,
                    "Experimental. Route these nets as a bus, NAME=PATTERN (repeatable): lane by lane on the same layers, e.g. 'DATA=/D[0-7]' or 'LCD=/LCD_*'. "
                    "PATTERN matches whole net names: * and ? as in net-class patterns, [N-M] a number in that range (doc 05 §38)");
  route->add_flag("--buses", r_job.detect_buses, "Experimental. Also find buses in the net names: nets differing only in a trailing index, four or more between the same two components");
  route->add_flag("--bus-first", ropt.bus_first, "Route the buses before everything else (default: each bus where the router's order puts its first connection)");
  route->add_option("--bus-skew-mm", r_job.bus_skew_mm, "Length-match the --bus groups: meanders until their lengths (tracks and via height, as KiCad's skew check) differ by at most this (0 = only the board's custom skew rules)");
  route->add_flag("--xsignals", r_job.xsignals, "Stitch signal paths across two-pin series passives (R/C/L/FB) for end-to-end bus skew matching and return-path audits");
  route->add_option("--xsignal-group", r_job.xsignal_groups, "Cross-passive xSignal group as NAME=PATTERN (repeatable, e.g. 'DQ=DQ[0-7]')");
  route->add_option("--xsignal-skew-mm", r_job.xsignal_skew_mm, "Skew limit in mm for --xsignal-group / stitched --xsignals (0 = bus skew or report only)");
  route->add_flag("--route-guides", r_job.route_guides, "Read corridor route guides from KiCad user layers (text labels starting with 'guide:<PATTERN>')");
  route->add_option("--route-guide", r_job.route_guide_specs, "Corridor route guide as PATTERN:x1,y1;x2,y2[:width=MM][:hard][:layer=L] (repeatable)");
  route->add_option("--swap-pins", r_job.swap_pins, "Pre-route swappable pin group as REF:P1,P2[,P3...] (repeatable, e.g. 'U1:1,2,3,4')");
  route->add_option("--swap-pins-file", r_job.swap_pins_file, "JSON or CSV file of swappable pin groups for pre-route ratsnest untangling");
  route->add_flag("--auto-swap-passives", r_job.auto_swap_passives, "Automatically flip symmetric two-pin non-polarized passives (R/C/L/FB) when it reduces crossings/wirelength");
  route->add_option("--swap-report", r_job.swap_report_out, "Write JSON pin-swap back-annotation report to FILE");
  route->add_option("--max-neck-mm", r_job.max_neck_mm, "Maximum neck-down length in mm: splits long narrowed tracks so their body widens to class width and flags runs exceeding this (0 = off)");
  route->add_flag("!--no-field", ropt.field_heuristic, "Use the octile heuristic only (no cost-to-go fields)");
  int r_threads = 8;
  std::string r_kb = tmk::learn::KnowledgeBase::default_path();
  bool r_nokb = false;
  route->add_option("--kb", r_kb, "Knowledge base file (failure memory across runs)");
  route->add_flag("--no-kb", r_nokb, "Do not read or update the knowledge base");
  route->add_option("--class-cache-mb", ropt.class_cache_mb,
                    "Memory bound of each router's fixed-obstacle caches, in MB (0 = none; default 2048). Past it the oldest are freed and "
                    "computed again: more time, and the result may differ from an unbounded run (still deterministic)")
      ->check(CLI::NonNegativeNumber);
  route->add_option("--threads", r_threads,
                    "Threads for the portfolio (differently configured routers, best kept). Without --variants it is also the portfolio "
                    "size, except with --work, where all variants run and the output is identical for any thread count");
  int r_variants = 0;
  route->add_option("--variants", r_variants,
                    "Portfolio size (1 = single router; default: all with --work, else --threads); the output never depends on --threads "
                    "with --work. --time applies to each variant from its start");
  route->add_option("--no-tracks-on", r_job.no_tracks_on, "Copper layers that get no new tracks, e.g. In1.Cu,In2.Cu (vias still pass through and reach zone fills there)")
      ->delimiter(',');
  route->add_option("--layer-cost", r_job.layer_costs, "Track cost per layer as LAYER=FACTOR, e.g. In1.Cu=4,In2.Cu=4 (1 = normal, at most 1000)")->delimiter(',');
  route->add_option("--layer-dir", r_job.layer_dir, "Preferred direction per copper layer as LAYER=h|v|none, e.g. F.Cu=v,B.Cu=h (replaces the even/odd rule; strength --layer-dir-pen, 0.3 if not given)")
      ->delimiter(',');
  route->add_option("--layer-diag-pen", r_job.layer_diag_pen, "Extra cost (pitches per step) of 45-degree steps, as LAYER=PITCHES entries or one value for every layer, e.g. F.Cu=0.3")
      ->delimiter(',');
  route->add_flag("--fit-rules", r_job.fit_rules,
                  "Relax the rules the board's own pads and existing tracks already break (edge and hole clearance, clearance, minimum "
                  "width, annular ring) to what that copper has, and say so; the output then breaks the stated rules there too (doc 20 §2.8)");
  route->add_option("--fit-rules-from", r_job.fit_rules_from,
                    "Fit the rules to this board instead (an earlier layout of the same board): as --fit-rules, and each net class's track "
                    "width and via also come down to what its tracks there use")->check(CLI::ExistingFile);
  route->add_option("--fit-clearance-floor", r_job.fit_clearance_floor_mm, "With a rule fit: no clearance is fitted below this, mm (default 0.09)")->check(CLI::Range(0.0, 10.0));
  route->add_option("--fit-edge-floor", r_job.fit_edge_floor_mm, "With a rule fit: the copper-to-edge clearance is not fitted below this, mm (default 0)")->check(CLI::Range(0.0, 10.0));
  bool r_no_fill_planes = false;
  route->add_flag("--no-fill-planes", r_no_fill_planes,
                  "Keep saved zone fills as fixed copper and leave unfilled zones unfilled (default: fill unfilled zones in memory, route all pour "
                  "zones with --soft-zones, and refill saved fills afterwards)");
  route->add_option("--pour", r_job.pours,
                    "Add a copper pour before routing: auto (the ground net on the first inner layer, else the back layer, when the board has no "
                    "zone) or NET@LAYER; repeatable. Turns on --soft-zones; the pour is written with its fill")
      ->delimiter(',');
  route->add_option("--copper-layers", r_job.copper_layers, "Route with this many copper layers (even): inner layers are added, or empty ones removed, in the output too")
      ->check(CLI::Range(2, 32));
  std::vector<int> r_try_layers;
  bool r_finish = false, r_finish_masks = false, r_finish_fresh = false, r_finish_chains = false;
  std::vector<int> r_finish_layers;
  route->add_flag("--finish", r_finish,
                  "Rungs towards a complete board, each on top of the one before (what is routed stays): the run as given; then the open connections "
                  "with the rules fitted to the board's own copper (--fit-rules, or --fit-rules-from when given) and repair windows; then one rung per "
                  "--finish-layers entry. Stops at the first rung with nothing open; the summary's \"finish\" lists what each rung relaxed (doc 20 §2.12)");
  route->add_flag("--finish-chains", r_finish_chains, "With --finish: a rung before the added layers, and one after the last, that lifts the nets in the way of each open connection and routes them again (rip-up chains, as tracemaker chains --apply); kept when it leaves fewer open");
  route->add_flag("--finish-fresh", r_finish_fresh, "With --finish: a rung after the fitted rules that routes the board as given with the fitted rules from the start, kept when it leaves fewer open");
  route->add_flag("--finish-masks", r_finish_masks, "With --finish: a rung after the fitted rules where pad solder-mask openings no longer keep tracks out (--soft-pad-masks)");
  route->add_option("--finish-layers", r_finish_layers, "With --finish: later rungs that add this many copper layers to the board's count (e.g. 2,4); none by default")
      ->delimiter(',');
  route->add_option("--try-layers", r_try_layers,
                    "Layer-count advisor: route with each count (e.g. 2,4,6), fewest first, stop at the first that completes and write that board; "
                    "the summary's \"layers\" lists every count tried")
      ->delimiter(',');
  route->add_flag("--view", r_job.view, "Stream the routing live to the browser viewer");
  bool r_nofreeze = false;
  double r_fp_tol = -1;
  route->add_option("--return-paths", r_job.return_paths.name_patterns,
                    "After routing, audit the reference return of nets matching these KiCad wildcards (comma separated, e.g. 'DDR*'): copper under each trace on its reference layer, the "
                    "detour round voids, layer changes without a stitching via. Read-only; the report is in the log and the summary, the paths in the viewer (doc 05 §42)")
      ->delimiter(',');
  route->add_option("--return-path-classes", r_job.return_paths.net_classes, "With --return-paths: also the nets of these net classes")->delimiter(',');
  route->add_flag("--return-path-pairs", r_job.return_paths.diff_pairs, "Audit the nets that are halves of a differential pair too");
  route->add_option("--return-path-radius-mm", r_job.return_paths.stitch_radius_mm, "How far a stitching via or capacitor may be from a layer change (default 5)")->check(CLI::PositiveNumber);
  route->add_option("--footprint-refs", r_job.footprint_refs,
                    "Before routing, check every footprint against datasheet land patterns from this reference library (a directory or a JSON file; doc 05 §43). A footprint that differs from "
                    "its datasheet is an error and stops the job");
  route->add_option("--footprint-trusted", r_job.footprint_trusted, "With --footprint-refs: the trusted brand list (default: trusted_brands.txt beside the references); references of other brands give no verdict")
      ->check(CLI::ExistingFile);
  route->add_flag("--footprint-trust-all", r_job.footprint_trust_all, "With --footprint-refs: use the references of every brand (nobody vouched for them)");
  route->add_option("--footprint-require", r_job.footprint_opt.require, "With --footprint-refs: designators (KiCad wildcards, comma separated) that must have a trusted reference, else it is an error")->delimiter(',');
  route->add_flag("--footprint-warn-only", r_job.footprint_warn_only, "With --footprint-refs: report the discrepancies and route anyway");
  route->add_option("--footprint-tol-mm", r_fp_tol, "With --footprint-refs: tolerance of pad positions, sizes and drills in millimetres (default 0.05; a reference may set its own)")->check(CLI::NonNegativeNumber);
  route->add_flag("--si-rules", r_job.si_rules,
                  "JLCPCB's three routing rules at once (doc 05 §44): critical nets (from the component rules' roles and differential pairs) routed first, dearer vias for them (x3), and a cost "
                  "for their tracks over a void of the adjacent reference plane (+4 pitches per lattice step); each can be set with the options below instead. After "
                  "routing, layer changes of critical nets without a return via get one (doc 05 §57; --no-si-stitch)");
  route->add_flag("!--no-si-stitch", r_job.si_stitch,
                  "With --si-rules: no return-path stitching vias for the critical nets' layer changes that the reference-return audit finds without one (doc 05 §57)");
  route->add_option("--critical-nets", r_job.critical_nets, "Nets that are critical whatever their role, KiCad wildcards comma separated (e.g. 'CLK*,USB_D*'); they are tier 1, like clocks, and the nets found by --critical-auto follow in their own tiers")
      ->delimiter(',');
  route->add_flag("--critical-auto", r_job.critical_auto, "Critical nets from the component rules' roles (clock, crystal, USB, Ethernet, PCIe, DDR ...) and from differential pairs");
  route->add_flag("!--no-critical-audit", r_job.critical_audit,
                  "No reference-return audit of the nets --critical-auto would find; by default they are audited after the route, report only, on a board with a plane (doc 05 §81)");
  route->add_flag("--critical-first", r_job.critical_first, "Route the critical nets before all others, tier by tier (clocks and crystals, differential links, memory buses); --first-nets stay in front");
  auto* r_crit_via = route->add_option("--critical-via-cost", r_job.critical_via_mult, "A via costs a critical net this many times --via-cost-mm (default 1; 3 with --si-rules)")
                         ->check(CLI::Range(1.0, 100.0));
  route->add_option("--critical-via-max", r_job.critical_via_max, "Warn in the report when a critical net has more vias than this (0 = no limit)")->check(CLI::NonNegativeNumber);
  auto* r_split = route->add_option("--split-cost", r_job.split_cost,
                    "Cost, in pitches per lattice step, of a critical net's track over a void of the adjacent reference plane: a split, a slot or an antipad field (default 0; 4 with --si-rules)")
                      ->check(CLI::NonNegativeNumber);
  route->add_flag("--split-hard", r_job.split_hard, "Close plane voids to critical nets instead of charging for them: a critical net with no way round a split stays unrouted");
  route->add_flag("--no-freeze", r_nofreeze, "With --view: the viewer does not hold the scene on a routing stall (it normally freezes on the stuck net, with the rejected paths and what rejected them; Space resumes)");
  route->add_option("--record", r_job.record, "Write the routing events (JSON lines, time-stamped) to a file for replay; zstd-compressed if FILE ends in .zst");
  route->add_option("--view-host", r_job.view_host,
                    "Viewer bind address (default $TM_VIEW_HOST, else 127.0.0.1: this machine only). 0.0.0.0 or a LAN address lets other machines connect, and then a token is required");
  route->add_option("--view-token", r_job.view_token, "Token for a viewer that other machines can reach (16+ characters; default: a random one, printed in the URL)");
  route->add_flag("--view-insecure", r_job.view_insecure, "Serve a viewer that other machines can reach WITHOUT a token (anyone who can reach the port can watch the board)");
  route->add_option("--view-port", r_job.view_port, "Viewer port (default 8766)");
  route->add_option("--view-embed", r_job.view_embed, "Pages that may show the viewer in a frame, origins separated by spaces (e.g. a dashboard: http://host:8771); default: none");
  route->add_flag("--hold", r_job.hold, "Keep serving the viewer after routing finishes");
  route->add_option("--json", r_json, "Write a result summary as JSON");
  route->add_option("--report", r_job.report_out,
                    "Write a run report for designers: what was routed, what is open and why, the rules read and not read, the signal-integrity "
                    "audit, the DRC before and after, the options and the seed. HTML, or Markdown if FILE ends in .md. Every number in it is a "
                    "field of the --json summary (written to FILE.json when --json is not given)");
  route->add_option("--component-rules", r_job.component_rules,
                    "Component-aware rules (doc 15): off (default); report/soft write <output>.tracemaker.kicad_dru; on also routes "
                    "with the generated keep-outs (crystal, switching-regulator inductor) as in-memory rule areas")
      ->check(CLI::IsMember({"off", "report", "soft", "on"}));
  route->add_option("--rules-override", r_job.rules_override,
                    "User override file for --component-rules (JSON, doc 15 §6.3): disable rules, assert/deny categories, set parameters")
      ->check(CLI::ExistingFile);
  route->add_option("--advice", r_job.advice,
                    "Advice file (JSON, doc 17): typed hints (nets first, connection priority, layer costs, regions that reserve space for some nets). "
                    "They run as extra portfolio variants next to the unadvised ones, so the result is never worse")
      ->check(CLI::ExistingFile);
  route->add_option("--advice-variants", r_job.advice_variants, "Advised variants to add (default: the file's \"variants\", else 4)")->check(CLI::Range(1, 8));
  route->add_option("--advisor", r_job.advisor,
                    "A command (run with sh -c) that reads the stuck report (JSON) on stdin and writes an advice file on stdout; consulted only if the "
                    "route leaves connections open, then the board is routed again with its advice (advisors/ has a reference one)");
  route->add_option("--advisor-timeout", r_job.advisor_timeout_s, "Seconds the advisor may take (default 120; not counted as routing work)")->check(CLI::PositiveNumber);
  route->add_option("--advisor-rounds", r_job.advisor_rounds, "Consult the advisor again with the advised run's result while connections are open (default 1)")->check(CLI::Range(1, 8));
  route->add_flag("--advisor-redact", r_job.advisor_redact, "Send net and part names to the advisor as aliases (N1, P3), without part values or library ids; the advice is mapped back");
  route->add_option("--advice-out", r_job.advice_out, "Where the advisor's advice is saved (default <output>.advice.json); route again with --advice FILE to repeat the run");
  route->add_option("--stuck-report", r_job.stuck_report_out, "Write the stuck report (what failed and why, JSON) of the run the advisor sees, or the final one");
  std::string r_items;
  route->add_option("--emit-items", r_items, "Write the new tracks and vias as JSON (for the KiCad plugin)");
  route->add_flag("--widen-power", r_job.widen_power,
                  "After routing: widen new tracks that are narrower than their net class width back up to it where there is room, and nets "
                  "with a target (--widen-net, or a width the component rules computed) towards the target (doc 05 §39)");
  route->add_option("--power-width", r_job.power_width_mm,
                    "Route supply nets (GND*, VCC*, VDD*, VBUS*, VIN*, +..., 3V3, ...) at this width (mm) where it fits, necked to their pads, and "
                    "every net with a --widen-net or component-rule target at that target; the rest of a net falls back to its class width, then "
                    "--widen-power tops up (doc 05 §79). 0 = off")
      ->check(CLI::Range(0.0, 20.0));
  route->add_flag("--octilinear", r_job.octilinear,
                  "After routing: replace new tracks that run off the eight directions by doglegs of two tracks on them where the exact check "
                  "allows and no corner turns acute (doc 05 §80)");
  route->add_option("--octilinear-min-leg", r_job.octilinear_min_leg, "With --octilinear: the shortest leg a dogleg may have, in track widths (default 0.5; 0 = any)")
      ->check(CLI::Range(0.0, 20.0));
  route->add_flag("--gloss", r_job.gloss,
                  "After routing: eliminate redundant via pairs and THT-pad vias by layer pushing, merge collinear segments, straighten octilinear jogs, "
                  "and center axis-aligned tracks in their channels (exact DRC checked)");
  route->add_flag("--centerline-stubs", r_job.centerline_stubs,
                  "Before routing: emit DRC-clean exact centerline escape stubs out of tight fine-pitch SMD pads with zero lateral slack");
  route->add_flag("--replicate-channels", r_job.replicate_channels,
                  "Before routing: detect repeated isomorphic sub-circuits, route the template channel first, and replicate DRC-clean copper onto replicas");
  route->add_flag("--crosstalk-audit", r_job.crosstalk_audit,
                  "After routing: run a geometric 3W parallel-run crosstalk audit and include findings in the summary/log");
  route->add_option("--crosstalk-max-mm", r_job.crosstalk_max_mm,
                    "With --crosstalk-audit: flag accumulated parallel runs closer than 3W longer than this (mm, default 5.0)")
      ->check(CLI::NonNegativeNumber);
  route->add_option("--net-current", r_job.net_currents,
                    "Current-aware power sizing as PATTERN=AMPS (e.g. '+5V=3.0'); computes IPC-2221 trace width from stackup copper weight (repeatable)");
  route->add_option("--temp-rise-c", r_job.temp_rise_c,
                    "Allowed temperature rise (deg C, default 10) used with --net-current IPC-2221 trace sizing")
      ->check(CLI::Range(0.5, 100.0));
  route->add_flag("--power-vias", r_job.power_vias,
                  "With --net-current: add DRC-clean parallel via arrays at high-current layer transitions exceeding --via-current-a");
  route->add_option("--via-current-a", r_job.via_current_a,
                    "Rated current per via in Amps (default 1.0) for --power-vias parallel via arrays")
      ->check(CLI::PositiveNumber);
  route->add_option("--fab-preset", r_job.fab_preset,
                    "Apply a fab-house DFM capability floor before routing (e.g. jlcpcb-2l, jlcpcb-4l, pcbway-std, oshpark-4l; see `tracemaker dfm --list`)");
  route->add_flag("--layout-audit", r_job.layout_audit,
                  "After routing: audit the board against the 11 PCB layout rules (#101-#111) and include findings in the summary/log");
  route->add_flag("--decap-vias", r_job.decap_vias,
                  "After routing: place DRC-clean GND vias + stubs immediately adjacent to decoupling capacitor GND pads");
  route->add_flag("--edge-via-fence", r_job.edge_via_fence,
                  "After routing: place a DRC-clean ground stitching via fence along Edge.Cuts (skipping antenna/keep-out areas)");
  route->add_option("--edge-fence-pitch-mm", r_job.edge_fence_pitch_mm,
                    "Spacing between perimeter GND fence vias in mm (default 5.0) with --edge-via-fence")
      ->check(CLI::PositiveNumber);
  route->add_flag("--thermal-vias", r_job.thermal_vias,
                  "After routing: populate DRC-clean thermal via arrays inside exposed QFN/DFN/regulator thermal pads");
  route->add_option("--widen-net", r_job.widen_nets, "With --widen-power: target width for nets as PATTERN=WIDTH_MM, e.g. '+5V=0.8' or 'VBUS*=1' (repeatable)");
  route->add_option("--stitch-vias", r_job.stitch_vias,
                    "After routing: add stitching vias, a comma list. planes: vias of a plane's net on a grid where its fills overlap on two or more "
                    "layers; islands: one via for each piece of a fill that holds a pad but is cut off from its net, where the net's main fill lies "
                    "under it; return: a plane via near each via of the nets that need a reference plane (component rules, --stitch-return); "
                    "all: planes,return");
  route->add_option("--pour-after", r_job.pour_after,
                    "Copper layers (comma list) whose pours the routing pass does not see: a pad there reaches its net's plane on another "
                    "layer by a via instead of through a pour that later tracks can cut into pockets; the refill and repairs see them (D202)");
  route->add_flag("--thermal-lanes", r_job.thermal_lanes,
                  "Before routing, keep min_resolved_spokes of each thermal-relief pad's spoke corridors free of other nets' tracks and vias "
                  "(KiCad's starved_thermal; doc 18 §23 H7)");
  route->add_option("--rf-nets", r_job.rf_nets,
                    "RF nets, routed first at their class width (no neck-down), with no vias and no track on an inner layer: auto (the nets of a "
                    "class named RF*, *_RF*, ANT*, *50R or *50OHM) or comma-separated net patterns (doc 18 §23 H4)");
  route->add_option("--stitch-pitch", r_job.stitch_pitch_mm, "Grid pitch of plane stitching vias, mm (default 5.08, the catalogue's value)")->check(CLI::PositiveNumber);
  route->add_option("--stitch-distance", r_job.stitch_distance_mm, "Return-path stitching: largest distance from a signal via to its plane via, mm (default: the rule's, else 5.08)")
      ->check(CLI::PositiveNumber);
  route->add_option("--stitch-return", r_job.stitch_returns, "Return-path stitching for nets as PATTERN=PLANE_NET, e.g. 'USB_D*=GND' (repeatable). Return-path stitching from component rules is experimental");
  route->add_option("--pass-work", r_job.pass_work, "Work budget of each after-route pass, in exact checks (default 2,000,000)")->check(CLI::PositiveNumber);

  auto* rep = app.add_subcommand("report", "Render the run report from a route summary (route --json, with the sections route --report adds)");
  std::string rep_json, rep_out;
  rep->add_option("summary", rep_json, "Summary file (JSON)")->required()->check(CLI::ExistingFile);
  rep->add_option("-o,--output", rep_out, "Report file: HTML, or Markdown if it ends in .md")->required();

  auto* esc = app.add_subcommand("escape", "Escape feasibility of dense packages: pins that cannot leave their package under the board's rules");
  std::string esc_board, esc_json;
  esc->add_option("board", esc_board)->required()->check(CLI::ExistingFile);
  esc->add_option("--json", esc_json, "Write the analysis as JSON");
  bool esc_flow = false, esc_soft = false, esc_vop = false;
  double esc_vop_below = 2.0;
  esc->add_flag("--flow", esc_flow, "Also plan deep BGA arrays by min-cost flow and report the channel/layer assignment per ring");
  esc->add_flag("--soft-zones", esc_soft, "Zone fills do not block (as route --soft-zones): analyse what a refill would leave");
  esc->add_flag("--keep-vias-off-pads", esc_vop, "Vias keep clear of SMD pads narrower than --vias-off-pads-below (as route)");
  esc->add_option("--vias-off-pads-below", esc_vop_below, "Pad width (mm) below which --keep-vias-off-pads applies (default 2)");
  auto* pairs_cmd = app.add_subcommand("pairs", "Differential pairs of a routed board: coupled share, gap, intra-pair skew");
  std::string pr_board, pr_json;
  std::vector<std::string> pr_extra;
  pairs_cmd->add_option("board", pr_board)->required()->check(CLI::ExistingFile);
  pairs_cmd->add_option("--pair", pr_extra, "Also measure this pair (NET_A,NET_B), e.g. USB nets named DP/DM");
  pairs_cmd->add_option("--json", pr_json, "Write the measurements as JSON");
  auto* buses_cmd = app.add_subcommand("buses", "Buses of a routed board: members routed, vias and layers per member, lengths and skew (exit 4 when a limit is missed)");
  std::string bu_board, bu_json;
  std::vector<std::string> bu_specs;
  bool bu_detect = false;
  double bu_skew = 0;
  buses_cmd->add_option("board", bu_board)->required()->check(CLI::ExistingFile);
  buses_cmd->add_option("--bus", bu_specs, "A bus as NAME=PATTERN (repeatable), as in route");
  buses_cmd->add_flag("--buses", bu_detect, "Also find buses in the net names, as in route");
  buses_cmd->add_option("--bus-skew-mm", bu_skew, "Skew limit of the --bus groups (0 = only the board's custom skew rules)");
  buses_cmd->add_option("--json", bu_json, "Write the measurements as JSON");
  auto* rp_cmd = app.add_subcommand("return-paths", "Reference-return audit of high-speed nets: copper under each trace on its reference layer, the detour round voids, layer changes without a stitch (read-only; doc 05 §42)");
  std::string rp_board, rp_json, rp_host, rp_token;
  tmk::analysis::ReturnPathOptions rp_opt;
  std::vector<std::string> rp_refs;
  bool rp_strict = false, rp_view = false, rp_refill = false, rp_norefill = false, rp_insecure = false;
  int rp_port = 8766;
  rp_cmd->add_option("board", rp_board)->required()->check(CLI::ExistingFile);
  rp_cmd->add_option("--nets", rp_opt.name_patterns, "Nets to analyse, KiCad wildcards, comma separated (e.g. 'DDR*,*CLK*')")->delimiter(',');
  rp_cmd->add_option("--netclass", rp_opt.net_classes, "Also the nets of these net classes")->delimiter(',');
  rp_cmd->add_flag("--diff-pairs", rp_opt.diff_pairs, "Also the nets that are halves of a differential pair (names ending in P/N or +/-)");
  rp_cmd->add_flag("--xsignals", rp_opt.follow_xsignals, "Follow selected nets across two-pin series passives (R/C/L/FB)");
  rp_cmd->add_option("--reference-layer", rp_refs, "PATTERN=LAYER: the reference layer of the nets that match, instead of the adjacent layer with the most copper under the trace (repeatable)");
  rp_cmd->add_option("--stitch-radius-mm", rp_opt.stitch_radius_mm, "How far a stitching via or a capacitor may be from a layer change (default 5)")->check(CLI::PositiveNumber);
  rp_cmd->add_option("--warn-detour-mm", rp_opt.warn_detour_mm, "Warn when a net's return detours more than this (default 2)");
  rp_cmd->add_option("--warn-separation-mm", rp_opt.warn_separation_mm, "Warn when the return gets farther than this from the trace (default 1)");
  rp_cmd->add_option("--min-void-mm", rp_opt.min_void_mm, "Stretches without copper shorter than this are ignored (default 0.1)");
  rp_cmd->add_option("--sample-mm", rp_opt.sample_mm, "Spacing of the samples along a trace (default 0.05)")->check(CLI::PositiveNumber);
  rp_cmd->add_flag("--refill", rp_refill, "Refill every zone with the engine's refill instead of using the fills in the file");
  rp_cmd->add_flag("--no-refill", rp_norefill, "Do not refill zones that have no fill (they are then not reference copper)");
  rp_cmd->add_option("--json", rp_json, "Write the report as JSON");
  rp_cmd->add_flag("--strict", rp_strict, "Exit 4 when any net has a warning (a threshold or a missing stitch)");
  rp_cmd->add_flag("--view", rp_view, "Serve the board and the return paths to the live viewer (until interrupted)");
  rp_cmd->add_option("--view-port", rp_port, "Viewer port (default 8766)");
  rp_cmd->add_option("--view-host", rp_host, "Viewer bind address (default $TM_VIEW_HOST, else 127.0.0.1; another address needs a token)");
  rp_cmd->add_option("--view-token", rp_token, "Token for a viewer other machines can reach (16+ characters; default a random one)");
  rp_cmd->add_flag("--view-insecure", rp_insecure, "A viewer other machines can reach, without a token");
  auto* fc_cmd = app.add_subcommand("footprint-check", "Check every footprint against datasheet land patterns from a reference library of trusted brands: pad count, positions, sizes, drills, mirroring (read-only; doc 05 §43)");
  std::string fc_board, fc_refs, fc_trusted, fc_json, fc_host, fc_token;
  tmk::analysis::FootprintCheckOptions fc_opt;
  bool fc_trust_all = false, fc_strict = false, fc_all = false, fc_view = false, fc_insecure = false;
  int fc_port = 8766;
  fc_cmd->add_option("board", fc_board)->required()->check(CLI::ExistingFile);
  fc_cmd->add_option("--refs", fc_refs, "The reference library: a directory of JSON files (and a trusted_brands.txt) or one JSON file")->required();
  fc_cmd->add_option("--trusted-brands", fc_trusted, "The trusted brand list, one `Brand | alias` per line (default: trusted_brands.txt beside the references)")->check(CLI::ExistingFile);
  fc_cmd->add_flag("--trust-all", fc_trust_all, "Use the references of every brand (nobody vouched for them; the report says so)");
  fc_cmd->add_option("--only", fc_opt.only, "Check only these designators (KiCad wildcards, comma separated)")->delimiter(',');
  fc_cmd->add_option("--require", fc_opt.require, "Designators that must have a trusted reference; without one it is an error (e.g. 'U*,J*')")->delimiter(',');
  fc_cmd->add_option("--mpn-field", fc_opt.mpn_fields, "Footprint properties that hold the manufacturer part number, besides MPN, Manufacturer_Part_Number and the like")->delimiter(',');
  fc_cmd->add_option("--position-tol-mm", fc_opt.position_tol_mm, "Pad position tolerance (default 0.05; a reference may set its own)")->check(CLI::NonNegativeNumber);
  fc_cmd->add_option("--size-tol-mm", fc_opt.size_tol_mm, "Pad size tolerance (default 0.05)")->check(CLI::NonNegativeNumber);
  fc_cmd->add_option("--drill-tol-mm", fc_opt.drill_tol_mm, "Drill size tolerance (default 0.05)")->check(CLI::NonNegativeNumber);
  fc_cmd->add_flag("--all", fc_all, "Also list the footprints that are fine and those without a reference");
  fc_cmd->add_option("--json", fc_json, "Write the report as JSON");
  fc_cmd->add_flag("--strict", fc_strict, "Exit 4 on warnings too (a reference from an untrusted brand, a peg the datasheet does not show)");
  fc_cmd->add_flag("--view", fc_view, "Serve the board and the findings to the live viewer (until interrupted)");
  fc_cmd->add_option("--view-port", fc_port, "Viewer port (default 8766)");
  fc_cmd->add_option("--view-host", fc_host, "Viewer bind address (default $TM_VIEW_HOST, else 127.0.0.1; another address needs a token)");
  fc_cmd->add_option("--view-token", fc_token, "Token for a viewer other machines can reach (16+ characters; default a random one)");
  fc_cmd->add_flag("--view-insecure", fc_insecure, "A viewer other machines can reach, without a token");
  auto* advice_cmd = app.add_subcommand("advice-check", "Check an advice file (doc 17) against a board: the refusals `route --advice` would give, and what each hint does");
  std::string ac_board, ac_advice, ac_json;
  advice_cmd->add_option("board", ac_board)->required()->check(CLI::ExistingFile);
  advice_cmd->add_option("advice", ac_advice, "Advice file (JSON)")->required()->check(CLI::ExistingFile);
  advice_cmd->add_option("--json", ac_json, "Write what each hint became as JSON");
  tmk::session::DaemonOptions dm_opt;
  bool dm_print_socket = false;
  auto* daemon_cmd = app.add_subcommand("daemon", "Hold board sessions between clients (the KiCad plugin's \"route selected nets\") on a Unix socket, JSON lines (doc 19 §10)");
  daemon_cmd->add_option("--socket", dm_opt.socket, "Socket path (default $XDG_RUNTIME_DIR/tracemaker/daemon.sock, else /tmp/tracemaker-UID/daemon.sock)");
  daemon_cmd->add_option("--idle-exit", dm_opt.idle_exit_s, "Exit after this many seconds without a client (0 = never)")->default_val(1800)->check(CLI::NonNegativeNumber);
  daemon_cmd->add_option("--max-sessions", dm_opt.max_sessions, "Sessions held at once; the least recently used is closed beyond this")->default_val(4)->check(CLI::Range(1, 64));
  daemon_cmd->add_option("--threads", dm_opt.threads, "Portfolio threads of a route call with several variants (the result does not depend on it)")->default_val(4);
  daemon_cmd->add_flag("--gpu", dm_opt.use_gpu, "Cost-to-go fields on the GPU (default: the CPU reference; same results)");
  daemon_cmd->add_flag("--print-socket", dm_print_socket, "Print the default socket path and exit");
  auto* session_cmd = app.add_subcommand("session", "Serve a board session to an agent over MCP (stdin/stdout) or JSON lines: list open connections, route with hints, rip, undo, save (doc 19)");
  std::string se_board, se_out, se_log, se_replay, se_host, se_token;
  std::uint64_t se_seed = 1;
  long se_limit = 0;
  int se_threads = 4, se_port = 8766;
  bool se_jsonl = false, se_gpu = false, se_view = false, se_insecure = false;
  session_cmd->add_option("board", se_board)->required()->check(CLI::ExistingFile);
  session_cmd->add_option("--out", se_out, "Where the `save` tool writes the board (without it `save` is refused; the agent cannot name a path)");
  session_cmd->add_option("--seed", se_seed, "Router seed of a route call that gives none")->default_val(1);
  session_cmd->add_option("--work-limit", se_limit, "Search work (steps) of the whole session; 0 = none")->default_val(0);
  session_cmd->add_option("--threads", se_threads, "Portfolio threads of a route call with several variants (the result does not depend on it)")->default_val(4);
  session_cmd->add_option("--log", se_log, "Write every call, result digest and state digest here (JSON lines), to replay the session");
  session_cmd->add_option("--replay", se_replay, "Run the calls of this log again and check every digest instead of serving an agent");
  session_cmd->add_flag("--jsonl", se_jsonl, "JSON lines ({\"tool\": NAME, \"args\": {...}} per line) instead of MCP");
  session_cmd->add_flag("--gpu", se_gpu, "Cost-to-go fields on the GPU (default: the CPU reference; same results)");
  session_cmd->add_flag("--view", se_view, "Stream the router's events to the browser viewer, so a person can watch the agent");
  session_cmd->add_option("--view-host", se_host, "Viewer bind address (default $TM_VIEW_HOST, else 127.0.0.1; another address needs a token)");
  session_cmd->add_option("--view-port", se_port, "Viewer port")->default_val(8766);
  session_cmd->add_option("--view-token", se_token, "Token for a viewer other machines can reach");
  session_cmd->add_flag("--view-insecure", se_insecure, "A viewer other machines can reach WITHOUT a token");
  auto* style_cmd = app.add_subcommand("style", "Style metric of a routed board: bends, acute angles, stair-steps, detours (doc 05 §39)");
  std::string sty_board, sty_json;
  bool sty_conn = false;
  style_cmd->add_option("board", sty_board)->required()->check(CLI::ExistingFile);
  style_cmd->add_option("--json", sty_json, "Write the metric as JSON");
  style_cmd->add_flag("--connections", sty_conn, "With --json: also one row per connection");
  auto* causes_cmd = app.add_subcommand("causes", "Why connections stay open on a routed board: each open connection is routed again with other nets' copper removed near its ends, away from them or everywhere (doc 05 §55)");
  std::string ca_board, ca_json;
  tmk::app::CausesOptions ca_opt;
  causes_cmd->add_option("board", ca_board, "A routed board")->required()->check(CLI::ExistingFile);
  causes_cmd->add_option("--json", ca_json, "Write the classification as JSON");
  causes_cmd->add_option("--rules-from", ca_opt.rules_from, "Read the design rules beside this board instead")->check(CLI::ExistingFile);
  causes_cmd->add_option("--baseline-work", ca_opt.baseline_work, "Work of the run on the board as it is (default 10 M)");
  causes_cmd->add_option("--work", ca_opt.work, "Work of each run on a changed copy, per net (default 2 M)");
  causes_cmd->add_option("--radius", ca_opt.radius_mm, "Near an end: within this distance (mm) of an end pad (default 2)")->check(CLI::Range(0.1, 20.0));
  causes_cmd->add_option("--threads", ca_opt.threads, "Nets classified at once (the result does not depend on it; default 8)")->check(CLI::Range(1, 256));
  causes_cmd->add_option("--seed", ca_opt.seed, "Router seed (default 1)");
  causes_cmd->add_flag("--baseline-only", ca_opt.baseline_only, "Only the run on the board as it is (for a copy with more layers)");
  causes_cmd->add_flag("--soft-zones", ca_opt.soft_zones, "Zone fills do not block other nets (as route --soft-zones)");
  causes_cmd->add_flag("!--no-fill-planes", ca_opt.fill_planes, "Do not fill zones that have no fill (route fills them in memory and routes soft)");
  auto* chains_cmd = app.add_subcommand("chains", "How deep a rip-up chain each open connection of a routed board needs: the nets to lift for it, and whether they route again (a measurement; doc 20 §2.9)");
  std::string ch_board, ch_json;
  tmk::app::ChainsOptions ch_opt;
  chains_cmd->add_option("board", ch_board, "A routed board")->required()->check(CLI::ExistingFile);
  chains_cmd->add_option("--json", ch_json, "Write the measurement as JSON");
  chains_cmd->add_option("--rules-from", ch_opt.rules_from, "Read the design rules beside this board instead")->check(CLI::ExistingFile);
  chains_cmd->add_option("--baseline-work", ch_opt.baseline_work, "Work of the run on the board as it is (default 10 M)");
  chains_cmd->add_option("--work", ch_opt.work, "Work of each run on a changed copy (default 2 M)");
  chains_cmd->add_option("--max-depth", ch_opt.max_depth, "Chains deeper than this are given up (default 4)")->check(CLI::Range(1, 16));
  chains_cmd->add_option("--max-nets", ch_opt.max_nets, "Chains that lift more nets than this are given up (default 32)")->check(CLI::Range(1, 1000));
  chains_cmd->add_option("--rip-mm", ch_opt.rip_mm, "A blocking net's copper is lifted within this distance of the new route, mm (default 1; 0 = the whole net)")->check(CLI::Range(0.0, 100.0));
  chains_cmd->add_option("--apply", ch_opt.apply_out, "Put the chains that close on the board, one open connection after the other, and write it here (only when fewer connections are open than on the input)");
  chains_cmd->add_option("--threads", ch_opt.threads, "Open connections measured at once (the result does not depend on it; default 8)")->check(CLI::Range(1, 256));
  chains_cmd->add_option("--seed", ch_opt.seed, "Router seed (default 1)");
  chains_cmd->add_flag("--soft-zones", ch_opt.soft_zones, "Zone fills do not block other nets (as route --soft-zones)");
  chains_cmd->add_flag("!--no-fill-planes", ch_opt.fill_planes, "Do not fill zones that have no fill");
  auto* fit_cmd = app.add_subcommand("fit-rules", "Rules a board's own copper breaks, and the values route --fit-rules would relax them to (read-only; doc 20 §2.8)");
  std::string fi_board, fi_from, fi_json;
  fit_cmd->add_option("board", fi_board, "A board (its project files supply the rules)")->required()->check(CLI::ExistingFile);
  fit_cmd->add_option("--from", fi_from, "Fit to this board's copper instead (an earlier layout of the same board)")->check(CLI::ExistingFile);
  fit_cmd->add_option("--json", fi_json, "Write the fit as JSON");
  auto* cuts_cmd = app.add_subcommand("cuts", "Cut test of a routed board's topology: cuts between pads and vias that cannot hold their wires, vias with no room in their cell (doc 05 §67)");
  std::string cu_board, cu_rules, cu_json;
  double cu_clearance = -1, cu_max_gap = 2.0;
  cuts_cmd->add_option("board", cu_board, "A routed board")->required()->check(CLI::ExistingFile);
  cuts_cmd->add_option("--json", cu_json, "Write the over-full cuts and the vias without room as JSON");
  cuts_cmd->add_option("--rules-from", cu_rules, "Read the design rules beside this board instead")->check(CLI::ExistingFile);
  cuts_cmd->add_option("--clearance", cu_clearance, "Judge against this clearance (mm) instead of the board's")->check(CLI::NonNegativeNumber);
  cuts_cmd->add_option("--max-gap", cu_max_gap, "Check cuts up to this gap (mm, default 2)")->check(CLI::PositiveNumber);
  auto* walled_cmd = app.add_subcommand("walled", "Pins no track can leave past the board's fixed copper on any layer, with no room for a via (doc 20 §2.4)");
  std::string wa_board, wa_json;
  std::vector<std::string> wa_pins;
  bool wa_soft = false, wa_vip = false;
  walled_cmd->add_option("board", wa_board, "A board")->required()->check(CLI::ExistingFile);
  walled_cmd->add_option("--pin", wa_pins, "Only these pins (REF.NUM; repeatable); by default every pad of a net with more than one pad");
  walled_cmd->add_option("--json", wa_json, "Write the walled-in pins as JSON");
  walled_cmd->add_flag("--soft-zones", wa_soft, "Zone fills of other nets, and net-less copper graphics on the pin, are no walls (route --soft-zones, --soft-copper-graphics)");
  walled_cmd->add_flag("--via-in-pad", wa_vip, "A via may sit in the pin's own pad (route --via-in-pad)");
  auto* layers_cmd = app.add_subcommand("layers", "Write a copy of a board with another copper layer count (inner layers added, or empty ones removed; doc 05 §53)");
  std::string ly_in, ly_out;
  int ly_count = 0;
  layers_cmd->add_option("board", ly_in)->required()->check(CLI::ExistingFile);
  layers_cmd->add_option("--count", ly_count, "Copper layers of the copy (even, 2 to 32)")->required()->check(CLI::Range(2, 32));
  layers_cmd->add_option("-o,--output", ly_out, "Output .kicad_pcb (the board's .kicad_pro and .kicad_dru are copied next to it)")->required();
  auto* build_cmd = app.add_subcommand("build", "From parked parts to a judged module in one command: board setup (outline, keep-in, planes), "
                                                  "placement, routing, silkscreen tidy and KiCad's DRC with schematic parity (doc 18 §23 H9)");
  tmk::app::BuildOptions bo;
  build_cmd->add_option("board", bo.board, "Input .kicad_pcb (parts parked, as after updating the board from the schematic)")->required()->check(CLI::ExistingFile);
  build_cmd->add_option("-o,--output", bo.out_dir, "Output folder: <name>.kicad_pcb is the result; each step's files, logs and build.json beside it")->required();
  build_cmd->add_option("--outline", [&bo](const std::vector<std::string>& v) {
    const auto x = v.front().find('x');
    if (x == std::string::npos) return false;
    bo.outline_w = std::stod(v.front().substr(0, x));
    bo.outline_h = std::stod(v.front().substr(x + 1));
    return bo.outline_w > 0 && bo.outline_h > 0;
  }, "Add an Edge.Cuts rectangle WxH mm centred on --centre (the board must have no outline yet)");
  build_cmd->add_option("--centre", bo.centre, "With --outline: the footprint whose origin is the board's centre (locked)");
  build_cmd->add_option("--keep-in-mm", bo.keep_in_mm, "Keep footprints this far inside the outline (rule areas; castellations)")->check(CLI::NonNegativeNumber);
  build_cmd->add_option("--planes", bo.planes, "Plane zones as LAYER=NET, comma-separated, e.g. F.Cu=GND,In1.Cu=GND,B.Cu=GND (solid pad connection)");
  build_cmd->add_option("--plane-inset-mm", bo.plane_inset_mm, "Planes: inset from the outline (default 0.25)");
  build_cmd->add_option("--netlist", bo.netlist, "KiCad netlist for pin types (default: <name>.net next to the board)");
  build_cmd->add_option("--rf-nets", bo.rf_nets, "RF nets for placement and routing: auto (default), patterns, or '' for none");
  build_cmd->add_option("--no-tracks-on", bo.no_tracks_on, "Copper layers routing leaves to the planes, e.g. In1.Cu");
  build_cmd->add_option("--place-time", bo.place_time_s, "Time stop of the placement's routability loop, s (default 1800)");
  build_cmd->add_option("--route-work", bo.route_work, "Routing work budget (default 50000000)");
  build_cmd->add_option("--route-time", bo.route_time_s, "Routing time stop, s (default 600)");
  build_cmd->add_option("--threads", bo.threads, "Threads (default 16)");
  build_cmd->add_option("--seed", bo.seed, "Seed (default 1)");
  build_cmd->add_option("--decap-hold-pct", bo.decap_hold_pct, "Placement: extra cost of a decoupling tie past 1.5 mm, percent (default 1500)")
      ->check(CLI::Range(0, 10000));
  build_cmd->add_option("--place-args", bo.place_args, "Extra tracemaker-place options for the placement step (one string; later options win)");
  build_cmd->add_option("--route-args", bo.route_args, "Extra tracemaker route options for the routing step (one string; later options win)");
  build_cmd->add_flag("!--no-silk", bo.silk, "Skip the silkscreen tidy pass");
  build_cmd->add_flag("!--no-drc", bo.drc, "Skip KiCad's DRC");
  auto* silk_cmd = app.add_subcommand("silk", "Move reference designators off pads, other silkscreen and other text after placement; "
                                                "hide those with no free place and name them (doc 18 §23 H10)");
  std::string sk_in, sk_out, sk_json;
  bool sk_keep = false;
  silk_cmd->add_option("board", sk_in)->required()->check(CLI::ExistingFile);
  silk_cmd->add_option("-o,--output", sk_out, "Output .kicad_pcb (the board's .kicad_pro and .kicad_dru are copied next to it)")->required();
  silk_cmd->add_option("--json", sk_json, "Write the changes as JSON");
  silk_cmd->add_flag("--no-hide", sk_keep, "Leave a reference with no free place where it is instead of hiding it");
  auto* srj_in = app.add_subcommand("srj-import", "Convert a Simple Route JSON problem (tscircuit) to a KiCad board with its project and rules");
  std::string si_in, si_out, si_json;
  double si_clearance = -1, si_hole = -1;
  srj_in->add_option("problem", si_in, "Simple Route JSON file")->required()->check(CLI::ExistingFile);
  srj_in->add_option("-o,--output", si_out, "Output .kicad_pcb (the .kicad_pro, and a .kicad_dru if needed, are written next to it)")->required();
  srj_in->add_option("--clearance-mm", si_clearance,
                     "Copper clearance (default: the problem's defaultObstacleMargin, else tscircuit's fallback of 0.15 mm)")
      ->check(CLI::NonNegativeNumber);
  srj_in->add_option("--hole-to-hole-mm", si_hole,
                     "Drill edge to drill edge clearance (default: the problem's via-hole / drill clearance fields, else no rule)")
      ->check(CLI::NonNegativeNumber);
  double si_margin = 0;
  bool si_unpointed = false;
  srj_in->add_flag("--unpointed-keepout", si_unpointed, "Pads of a net that no connection point lies on become keep-outs (fan-out problems)");
  srj_in->add_option("--outline-margin-mm", si_margin, "Grow the board outline by this on every side (breakout points on the bounds)")->check(CLI::NonNegativeNumber);
  srj_in->add_option("--json", si_json, "Write the conversion summary (counts, rules used, warnings) as JSON");
  auto* srj_out = app.add_subcommand("srj-export", "Write a routed board's copper as the `traces` of its Simple Route JSON problem");
  std::string so_board, so_problem, so_out, so_json;
  srj_out->add_option("board", so_board, "Routed .kicad_pcb made by srj-import")->required()->check(CLI::ExistingFile);
  srj_out->add_option("--problem", so_problem, "The Simple Route JSON problem the board was imported from")->required()->check(CLI::ExistingFile);
  srj_out->add_option("-o,--output", so_out, "Output Simple Route JSON (the problem plus traces)")->required();
  srj_out->add_option("--json", so_json, "Write the export summary (routed and unrouted connections) as JSON");
  auto* dseg = app.add_subcommand("debug-seg", "Explain the router's verdict on one segment");
  dseg->group("");
  std::string ds_board, ds_net;
  std::vector<double> ds_pts;
  int ds_layer = 0;
  double ds_width = 0.25;
  dseg->add_option("board", ds_board)->required();
  dseg->add_option("--pts", ds_pts)->expected(4)->required();
  dseg->add_option("--layer", ds_layer);
  dseg->add_option("--width", ds_width);
  dseg->add_option("--net", ds_net);
  auto* dbg = app.add_subcommand("debug-pad", "Print the router's legality map around a pad");
  dbg->group("");
  std::string d_board, d_ref, d_num;
  double d_pitch = 0.08, d_radius = 2.0, d_width = 0;
  bool d_via = false;
  dbg->add_option("board", d_board)->required();
  dbg->add_option("ref", d_ref)->required();
  dbg->add_option("pad", d_num)->required();
  dbg->add_option("--pitch", d_pitch);
  dbg->add_option("--radius", d_radius);
  dbg->add_option("--width", d_width);
  dbg->add_flag("--via", d_via, "Also print where a via of the pad's net is legal");

  auto* tui = app.add_subcommand("tui", "Choose the route options on a terminal screen, then run, print or save them");
  std::string t_board, t_out, t_config, t_keys;
  tui->add_option("board", t_board, "Board file to route");
  tui->add_option("-o,--output", t_out, "Output .kicad_pcb");
  tui->add_option("--config", t_config, "Options file to start from (if it exists) and to save to");
  auto* t_keys_opt = tui->add_option("--keys", t_keys, "Test: take these keys instead of opening the terminal, then print the command")->group("");
  bool t_jobs = false;
  tui->add_flag("--jobs", t_jobs, "Open on the jobs screen: this user's route runs, what each has left, its options and what to change on a rerun");

  auto* backann_cmd = app.add_subcommand("backannotate", "Back-annotate pin swaps from --swap-report JSON into KiCad schematic (.kicad_sch) files losslessly");
  std::string ba_report;
  std::vector<std::string> ba_schs;
  bool ba_dry_run = false, ba_json = false;
  backann_cmd->add_option("swap_report", ba_report, "Swap report JSON written by `route --swap-report`")->required();
  backann_cmd->add_option("schematics", ba_schs, "One or more .kicad_sch files to update in place")->required();
  backann_cmd->add_flag("--dry-run", ba_dry_run, "Compute and print what would change without modifying any file");
  backann_cmd->add_flag("--json", ba_json, "Print summary as JSON");

  auto* dfm_cmd = app.add_subcommand("dfm", "Audit a board against a fab-house DFM capability preset (JLCPCB, PCBWay, OSH Park, Eurocircuits)");
  std::string dfm_board;
  std::string dfm_preset = "jlcpcb-2l";
  bool dfm_list = false, dfm_json = false;
  dfm_cmd->add_option("board", dfm_board, "Input .kicad_pcb file");
  dfm_cmd->add_option("--preset", dfm_preset, "Fab preset id (default jlcpcb-2l; see --list)");
  dfm_cmd->add_flag("--list", dfm_list, "List all built-in fab-house presets and their minimum capabilities");
  dfm_cmd->add_flag("--json", dfm_json, "Print report as JSON");

  auto* layout_cmd = app.add_subcommand("layout-audit", "Audit a KiCad PCB against all 11 PCB layout rules (#101-#111)");
  std::string la_board;
  bool la_json = false, la_strict = false;
  layout_cmd->add_option("board", la_board, "Input .kicad_pcb file")->required();
  layout_cmd->add_flag("--json", la_json, "Print full findings as JSON");
  layout_cmd->add_flag("--strict", la_strict, "Exit with status 2 if any error-severity finding is reported");

  CLI11_PARSE(app, argc, argv);
  if (*tui) {
    // The screen ends in a `route` run, a printed command or nothing. A run goes through the parser again, exactly
    // as if the user had typed the command.
    std::vector<std::string> next;
    try {
      const int rc = cmd_tui(app, *route, t_board, t_out, t_config, t_keys, t_keys_opt->count() > 0, t_jobs, next);
      if (next.empty()) return rc;
      std::reverse(next.begin(), next.end());
      app.clear();
      app.parse(next);
    } catch (const CLI::ParseError& e) {
      return app.exit(e);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "error: %s\n", e.what());
      return 1;
    }
  }
  if (*route && !r_config.empty()) {
    // The file's options join the command line and the whole goes through the parser again, so a value from the
    // file is checked and converted exactly like a typed one.
    try {
      std::vector<std::string> all = config_args(*route, r_config);
      for (int i = argc - 1; i >= 1; --i) all.insert(all.begin(), argv[i]);
      std::reverse(all.begin(), all.end());
      app.clear();
      app.parse(all);
    } catch (const CLI::ParseError& e) {
      return app.exit(e);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "error: %s\n", e.what());
      return 1;
    }
  }
  try {
    if (*version) {
      std::printf("tracemaker %s\n", std::string(tmk::version()).c_str());
      return 0;
    }
    if (*gpu_info) return cmd_gpu_info();
    if (*inspect) {
      const auto lb = tmk::io::read_board_file(inspect_path);
      tmk::app::print_summary(lb.board, inspect_path);
      if (!inspect_json.empty()) {
        const auto rules = tmk::io::read_design_rules(inspect_path);
        tmk::app::write_truth_json(lb.board, inspect_json, &rules);
      }
      return 0;
    }
    if (*crules_cmd) return cmd_rules(cr_path, cr_mode, cr_json, cr_dru, cr_roles_from, cr_cat, cr_override, cr_parts);
    if (*parts_cmd) return cmd_parts(pt_board, pt_show, pt_json, pt_lib);
    if (*selftest) return cmd_selftest_edit(st_in, st_out);
    if (*srj_in) return cmd_srj_import(si_in, si_out, si_clearance, si_hole, si_json, si_margin, si_unpointed);
    if (*srj_out) return cmd_srj_export(so_board, so_problem, so_out, so_json);
    if (*dseg) return cmd_debug_seg(ds_board, ds_pts, ds_layer, ds_width, ds_net);
    if (*rep) {
      const auto summary = nlohmann::json::parse(std::ifstream(rep_json));
      std::ofstream(rep_out) << tmk::report::render(summary, tmk::report::format_for_path(rep_out), std::filesystem::path(rep_json).filename().string());
      std::printf("report written to %s\n", rep_out.c_str());
      return 0;
    }
    if (*esc) return cmd_escape(esc_board, esc_json, esc_flow, esc_soft, esc_vop ? esc_vop_below : 0.0);
    if (*pairs_cmd) return cmd_pairs(pr_board, pr_extra, pr_json);
    if (*buses_cmd) return cmd_buses(bu_board, bu_specs, bu_detect, bu_skew, bu_json);
    if (*advice_cmd) return cmd_advice_check(ac_board, ac_advice, ac_json);
    if (*daemon_cmd) {
      if (dm_print_socket) {
        std::printf("%s\n", (dm_opt.socket.empty() ? tmk::session::default_socket_path() : dm_opt.socket).c_str());
        return 0;
      }
      return tmk::session::run_daemon(dm_opt);
    }
    if (*session_cmd) return cmd_session(se_board, se_out, se_seed, se_limit, se_threads, se_gpu, se_log, se_jsonl, se_replay, se_view, se_port, se_host, se_token, se_insecure);
    if (*rp_cmd) {
      for (const auto& r : rp_refs) {
        const auto eq = r.rfind('=');
        if (eq == std::string::npos || eq == 0 || eq + 1 == r.size()) throw std::invalid_argument("--reference-layer: expected PATTERN=LAYER, got '" + r + "'");
        rp_opt.reference_layers.emplace_back(r.substr(0, eq), r.substr(eq + 1));
      }
      rp_opt.refill = !rp_norefill;
      return cmd_return_paths(rp_board, rp_opt, rp_refill, rp_strict, rp_json, rp_view, rp_port, rp_host, rp_token, rp_insecure);
    }
    if (*fc_cmd) return cmd_footprint_check(fc_board, fc_refs, fc_trusted, fc_trust_all, fc_opt, fc_all, fc_strict, fc_json, fc_view, fc_port, fc_host, fc_token, fc_insecure);
    if (*style_cmd) return cmd_style(sty_board, sty_json, sty_conn);
    if (*layers_cmd) return cmd_layers(ly_in, ly_count, ly_out);
    if (*build_cmd) {
      bo.self = tmk::platform::executable_path().string();
      return tmk::app::cmd_build(bo);
    }
    if (*silk_cmd) {
      auto lb = tmk::io::read_board_file(sk_in);
      tmk::passes::SilkOptions so;
      so.hide_when_stuck = !sk_keep;
      const auto r = tmk::passes::tidy_references(lb, so);
      lb.doc.save(sk_out);
      for (const char* ext : {".kicad_pro", ".kicad_dru"}) {
        const std::filesystem::path src = std::filesystem::path(sk_in).replace_extension(ext), dst = std::filesystem::path(sk_out).replace_extension(ext);
        if (std::filesystem::exists(src) && std::filesystem::absolute(src) != std::filesystem::absolute(dst))
          std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing);
      }
      std::printf("silk: %d references checked, %d clear, %d moved, %d hidden, %d left (no place), %d skipped (back side or odd angle)\n", r.checked, r.clear,
                  r.moved, r.hidden, r.stuck, r.skipped);
      for (const auto& c : r.changes)
        if (c.action != "moved") std::printf("  %s: %s\n", c.ref.c_str(), c.action.c_str());
      if (!sk_json.empty()) {
        nlohmann::json ch = nlohmann::json::array();
        for (const auto& c : r.changes) ch.push_back({{"ref", c.ref}, {"action", c.action}, {"x_mm", c.x_mm}, {"y_mm", c.y_mm}, {"angle", c.angle}});
        std::ofstream(sk_json) << nlohmann::json{{"checked", r.checked}, {"clear", r.clear}, {"moved", r.moved}, {"hidden", r.hidden},
                                                 {"stuck", r.stuck}, {"skipped", r.skipped}, {"changes", ch}}.dump(1) << "\n";
      }
      return 0;
    }
    if (*walled_cmd) return cmd_walled(wa_board, wa_pins, wa_soft, wa_vip, wa_json);
    if (*cuts_cmd) return cmd_cuts(cu_board, cu_rules, cu_clearance, cu_max_gap, cu_json);
    if (*fit_cmd) return cmd_fit_rules(fi_board, fi_from, fi_json);
    if (*chains_cmd) {
      const auto j = tmk::app::measure_chains(ch_board, ch_opt, true);
      if (!ch_json.empty()) std::ofstream(ch_json) << j.dump(1) << "\n";
      return 0;
    }
    if (*causes_cmd) {
      const auto j = tmk::app::classify_open_connections(ca_board, ca_opt, true);
      if (!ca_json.empty()) std::ofstream(ca_json) << j.dump(1) << "\n";
      return 0;
    }
    if (*backann_cmd) {
      const auto swaps = tmk::io::kicad::read_swap_report(ba_report);
      const auto r = tmk::io::kicad::backannotate_schematics(ba_schs, swaps, ba_dry_run);
      if (ba_json) {
        nlohmann::json j = {{"applied_label_swaps", r.applied_label_swaps},
                            {"applied_passive_flips", r.applied_passive_flips},
                            {"applied", r.applied},
                            {"skipped", r.skipped},
                            {"modified_files", r.modified_files},
                            {"dry_run", ba_dry_run}};
        std::printf("%s\n", j.dump(2).c_str());
      } else {
        std::printf("backannotate%s: %d label swap(s), %d passive flip(s), %zu skipped, %zu file(s) %s\n",
                    ba_dry_run ? " (dry-run)" : "", r.applied_label_swaps, r.applied_passive_flips, r.skipped.size(),
                    r.modified_files.size(), ba_dry_run ? "would be modified" : "modified");
        for (const auto& s : r.applied) std::printf("  applied: %s\n", s.c_str());
        for (const auto& s : r.skipped) std::printf("  skipped: %s\n", s.c_str());
      }
      return 0;
    }
    if (*dfm_cmd) {
      if (dfm_list) {
        if (dfm_json) {
          nlohmann::json arr = nlohmann::json::array();
          for (const auto& p : tmk::drc::all_fab_presets()) {
            arr.push_back({{"id", p.id}, {"name", p.name}, {"description", p.description},
                           {"min_track_mm", tmk::nm_to_mm(p.min_track_width)}, {"min_clearance_mm", tmk::nm_to_mm(p.min_clearance)},
                           {"min_via_mm", tmk::nm_to_mm(p.min_via_diameter)}, {"min_drill_mm", tmk::nm_to_mm(p.min_via_drill)},
                           {"min_annular_mm", tmk::nm_to_mm(p.min_annular_width)}, {"min_hole_clearance_mm", tmk::nm_to_mm(p.min_hole_clearance)},
                           {"min_edge_mm", tmk::nm_to_mm(p.min_edge_clearance)}});
          }
          std::printf("%s\n", arr.dump(2).c_str());
        } else {
          std::printf("%-16s  %-28s  track   clear   via/drill   annular  edge\n", "Preset", "Fab / Tier");
          for (const auto& p : tmk::drc::all_fab_presets()) {
            std::printf("%-16s  %-28s  %.3f   %.3f   %.3f/%.3f  %.3f    %.3f mm\n",
                        p.id.c_str(), p.name.c_str(), tmk::nm_to_mm(p.min_track_width), tmk::nm_to_mm(p.min_clearance),
                        tmk::nm_to_mm(p.min_via_diameter), tmk::nm_to_mm(p.min_via_drill),
                        tmk::nm_to_mm(p.min_annular_width), tmk::nm_to_mm(p.min_edge_clearance));
          }
        }
        return 0;
      }
      if (dfm_board.empty()) throw std::invalid_argument("dfm: give a .kicad_pcb file, or pass --list");
      const auto* fp = tmk::drc::find_fab_preset(dfm_preset);
      if (!fp) {
        std::string valid;
        for (const auto& p : tmk::drc::all_fab_presets()) valid += (valid.empty() ? "" : ", ") + p.id;
        throw std::invalid_argument("dfm: unknown preset '" + dfm_preset + "' (valid: " + valid + ")");
      }
      const auto lb = tmk::io::read_board_file(dfm_board);
      const auto rules = tmk::io::read_design_rules(dfm_board);
      const auto dfm_rep = tmk::drc::check_fab_dfm(lb.board, rules, *fp);
      if (dfm_json) {
        std::printf("%s\n", tmk::drc::fab_dfm_json(dfm_rep, *fp).dump(2).c_str());
      } else {
        std::printf("dfm (%s — %s): %s (%d violation%s, %d unconnected)\n",
                    fp->id.c_str(), fp->name.c_str(), dfm_rep.violations == 0 ? "PASS" : "FAIL",
                    dfm_rep.violations, dfm_rep.violations == 1 ? "" : "s", dfm_rep.unconnected);
        for (const auto& [t, c] : dfm_rep.by_type) std::printf("  %s: %d\n", t.c_str(), c);
      }
      return dfm_rep.violations == 0 ? 0 : 2;
    }
    if (*layout_cmd) {
      const auto lb = tmk::io::read_board_file(la_board);
      const auto rules = tmk::io::read_design_rules(la_board);
      const auto lar = tmk::analysis::audit_layout_rules(lb.board, rules);
      if (la_json) {
        std::printf("%s\n", tmk::analysis::layout_audit_json(lar).dump(2).c_str());
      } else {
        std::printf("layout-audit: %zu finding%s (VIPPO vias %d, test points %d/%d, thermal pads %d/%d)\n",
                    lar.findings.size(), lar.findings.size() == 1 ? "" : "s", lar.vippo_count,
                    lar.test_point_nets_covered, lar.test_point_nets_checked, lar.thermal_pads_with_vias, lar.thermal_pads_found);
        for (const auto& f : lar.findings) {
          std::printf("  #%d [%s] %s: %s\n", f.rule_number, f.severity.c_str(), f.target.c_str(), f.message.c_str());
        }
      }
      int errs = 0;
      for (const auto& f : lar.findings)
        if (f.severity == "error") ++errs;
      return (la_strict && errs > 0) ? 2 : 0;
    }
    if (*dbg) return cmd_debug_pad(d_board, d_ref, d_num, d_pitch, d_radius, d_width, d_via);
    if (*drc) return cmd_drc(drc_path, drc_json, static_cast<tmk::Coord>(drc_eps_um * 1000.0), drc_linear_zones, drc_refill);
    if (*pert) return cmd_perturb(pin, pout, pseed, ptracks, pvias, pmoves);
    if (*brk) {
      const int n = tmk::app::inject_defects(bk_in, bk_out, bk_manifest, bk_kind, bk_seed, bk_count);
      std::printf("%d %s defects injected\n", n, bk_kind.c_str());
      return 0;
    }
    if (*route) {
      if (!r_router_mode.empty()) {
        if (r_router_mode == "astar") {
          if (ropt.global_route || ropt.global_congestion)
            throw std::invalid_argument("--router-mode=astar conflicts with --global / --global-congestion");
        } else if (r_router_mode == "global") {
          ropt.global_route = true;
        } else if (r_router_mode == "global-confine") {
          ropt.global_route = true;
          ropt.global_confine = true;
        } else if (r_router_mode == "global-congestion") {
          ropt.global_congestion = true;
        }
      }
      tmk::route::check_layer_dir_specs(r_job.layer_dir, r_job.layer_diag_pen);  // a typo stops the run before the board is read
      ropt.pitch = static_cast<tmk::Coord>(r_pitch_um * 1000.0);
      if (!r_guide.empty()) {
        // [{"a":[x,y],"b":[x,y],"segs":[[x1,y1,x2,y2,layer],...],"vias":[[x,y],...]}]: Simple Route JSON millimetres, y up.
        const auto gj = nlohmann::json::parse(std::ifstream(r_guide));
        auto pt = [](double x, double y) { return tmk::geom::Point{tmk::mm_to_nm(x), -tmk::mm_to_nm(y)}; };
        for (const auto& g : gj) {
          tmk::route::RouterOptions::GuidePath gp;
          gp.a = pt(g["a"][0].get<double>(), g["a"][1].get<double>());
          gp.b = pt(g["b"][0].get<double>(), g["b"][1].get<double>());
          for (const auto& sg : g["segs"]) {
            gp.segs.push_back({pt(sg[0].get<double>(), sg[1].get<double>()), pt(sg[2].get<double>(), sg[3].get<double>())});
            gp.seg_layer.push_back(sg[4].get<int>());
          }
          for (const auto& v : g["vias"]) gp.vias.push_back(pt(v[0].get<double>(), v[1].get<double>()));
          ropt.guides.push_back(std::move(gp));
        }
      }
      ropt.pair_skew = static_cast<tmk::Coord>(r_pair_skew_mm * 1e6);
      ropt.pair_leg_max = static_cast<tmk::Coord>(std::llround(r_pair_leg_mm * 1e6));
      ropt.pair_retry_leg = static_cast<tmk::Coord>(std::llround(r_pair_retry_leg_mm * 1e6));
      ropt.gpu_device = tmk::app::default_gpu_device(!r_nogpu);
      auto job = std::move(r_job);
      job.in = r_in;
      job.reroute = r_reroute;
      job.warm_pcb = r_warm_pcb;
      job.refill_repair = !r_no_repair;
      job.island_repair = r_island_repair;
      job.fill_planes = !r_no_fill_planes;
      job.view_freeze = !r_nofreeze;
      job.critical_via_given = r_crit_via->count() > 0;
      job.split_cost_given = r_split->count() > 0;
      if (r_fp_tol >= 0) job.footprint_opt.position_tol_mm = job.footprint_opt.size_tol_mm = job.footprint_opt.drill_tol_mm = r_fp_tol;
      job.out = r_out;
      job.opt = ropt;
      job.threads = r_threads;
      job.variants = r_variants;
      job.kb_path = r_nokb ? std::string() : r_kb;
      job.items_out = r_items;
      job.json_out = r_json;
      // The options as given (command line and --config), for the run report: what a reader needs to repeat the run.
      job.options_given = nlohmann::json::array();
      for (const CLI::Option* o : route->get_options()) {
        if (o->count() == 0 || o->get_name() == "board" || o->get_name() == "--help") continue;
        std::string v;
        for (const auto& r : o->results()) v += (v.empty() ? "" : ",") + r;
        if (o->get_name() == "--view-token") v = "(not recorded)";  // it opens the viewer to whoever reads a shared summary or report
        if (o->get_name() == "--view-embed") v = "(not recorded)";  // the pages allowed to embed the viewer: the machine's addresses
        job.options_given.push_back({{"name", o->get_name()}, {"value", v.empty() ? std::string("on") : v}});
      }
      if (r_finish) {
        if (!r_try_layers.empty()) throw std::invalid_argument("--finish and --try-layers: give one (--finish-layers adds layers as later rungs)");
        job.log = [](const std::string& line) {
          std::printf("%s\n", line.c_str());
          std::fflush(stdout);
        };
        return tmk::app::run_finish(std::move(job), r_finish_layers, r_finish_masks, r_finish_fresh, r_finish_chains).exit_code();
      }
      if (!r_try_layers.empty()) {
        if (job.copper_layers > 0) throw std::invalid_argument("--try-layers and --copper-layers: give one");
        job.log = [](const std::string& line) {
          std::printf("%s\n", line.c_str());
          std::fflush(stdout);
        };
        return tmk::app::run_layer_advisor(std::move(job), r_try_layers).exit_code();
      }
      return cmd_route(std::move(job));
    }
    if (*rt) {
      int bad = 0, ok = 0;
      for (const auto& f : rt_files) {
        try {
          const auto lb = tmk::io::read_board_file(f);
          if (lb.doc.write() != lb.doc.text()) throw std::runtime_error("write differs from input");
          if (!lb.board.warnings.empty()) std::printf("WARN %s: %s\n", f.c_str(), lb.board.warnings.front().c_str());
          ++ok;
        } catch (const std::exception& e) {
          ++bad;
          std::printf("FAIL %s: %s\n", f.c_str(), e.what());
        }
      }
      std::printf("%d ok, %d failed\n", ok, bad);
      return bad ? 1 : 0;
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 1;
}

int main(int argc, char** argv) {
  tmk::live::start(argc, argv);  // the live page (core/live.hpp); TM_LIVE=0 turns it off
  const int code = run_main(argc, argv);
  tmk::live::finish(code);
  return code;
}
