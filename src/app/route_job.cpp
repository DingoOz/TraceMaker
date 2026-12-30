// SPDX-License-Identifier: GPL-3.0-or-later
#include "app/route_job.hpp"

#include "app/chains.hpp"

#include <cstdlib>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <regex>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "advice/advice.hpp"
#include "analysis/crosstalk.hpp"
#include "analysis/escape_proof.hpp"
#include "analysis/layout_rules.hpp"
#include "analysis/return_path.hpp"
#include "advice/advisor.hpp"
#include "advice/stuck_report.hpp"
#include "core/live.hpp"
#include "core/printf_format.hpp"
#include "core/version.hpp"
#include "crules/critical.hpp"
#include "crules/engine.hpp"
#include "crules/parts.hpp"
#include "crules/names.hpp"
#include "drc/copper.hpp"
#include "drc/drc.hpp"
#include "drc/fab_presets.hpp"
#include "drc/fit_rules.hpp"
#include "route/obstacles.hpp"
#include "drc/refill.hpp"
#include "drc/rule_engine.hpp"
#include "geom/clip.hpp"
#include "route/diff_pair.hpp"
#include "route/layer_limits.hpp"
#include "route/route_guide.hpp"
#include "route/xsignal.hpp"
#include "passes/pin_swap.hpp"
#include "gpu/device.hpp"
#include "io/kicad/board_editor.hpp"
#include "io/kicad/board_reader.hpp"
#include "io/kicad/project_reader.hpp"
#include "learn/knowledge_base.hpp"
#include "passes/pour.hpp"
#include "passes/stitch.hpp"
#include "passes/style.hpp"
#include "passes/thermal_lanes.hpp"
#include "passes/octilinear.hpp"
#include "passes/gloss.hpp"
#include "passes/layout_fixes.hpp"
#include "passes/multichannel.hpp"
#include "passes/power_integrity.hpp"
#include "passes/widen.hpp"
#include "route/centerline_stub.hpp"
#include "report/render.hpp"
#include "report/run_report.hpp"
#include "server/messages.hpp"
#include "server/replay_log.hpp"
#include "server/viewer_server.hpp"

namespace tmk::app {
namespace {

// Crossings per connection above which a two-layer board is flagged for more layers (M26 F9). On srj20 the eight boards above it were never
// routed clean; the highest board that was is 11.0 (bench/records/m26/f9).
constexpr double kTwoLayerCrossings = 11.5;

// A supply net by its name (D184): the last hierarchy component is GND, VCC, VDD, VSS, VEE, VBUS, VIN, VBAT, VSYS, VMOT, VPP or PWR
// (optionally with an A/D/P prefix and an A/D/IO/Q suffix, then '_', '-', '.', '+', a digit or nothing), starts with '+', or is a voltage
// such as 3V3, 5V, -12V or 1.8V. Stricter than crules::power_like_name (D25, a soft placer objective), which also takes sense lines
// (VInSense) and KiCad's pin-derived names (Net-(U4-LOCAL_PWR...)): widening those costs room for nothing.
bool supply_net_name(std::string_view name) {
  static const std::regex word(R"(^(A|D|P)?(GND|VCC|VDD|VSS|VEE|VBUS|VIN|VBAT|VBATT|VSYS|VMOT|VPP|PWR)(A|D|IO|Q)?([-_.+0-9].*)?$)", std::regex::icase);
  static const std::regex volts(R"(^[+-]?[0-9]+([.,][0-9]+)?V([0-9]+)?(_.*)?$)", std::regex::icase);
  const std::string leaf(crules::net_leaf(name));
  if (leaf.empty()) return false;
  if (leaf[0] == '+') return true;
  return std::regex_match(leaf, word) || std::regex_match(leaf, volts);
}

TM_PRINTF_FORMAT(1, 2) std::string fmt(const char* f, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, f);
  const int n = std::vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  if (n < 0) return {};
  if (static_cast<std::size_t>(n) < sizeof buf) return std::string(buf, static_cast<std::size_t>(n));
  std::string s(static_cast<std::size_t>(n) + 1, '\0');
  va_start(ap, f);
  std::vsnprintf(s.data(), s.size(), f, ap);
  va_end(ap);
  s.resize(static_cast<std::size_t>(n));
  return s;
}

// Records router events (JSON lines with a time stamp) for replay, e.g. comparison videos. A path ending in
// ".zst" is written zstd-compressed (server/replay_log.hpp, decision D45).
class FileSink final : public events::Sink {
 public:
  explicit FileSink(const std::string& path) : w_(path), t0_(std::chrono::steady_clock::now()) {}
  void publish(std::string json) override {
    if (json.size() < 2 || json.front() != '{') return;
    const bool stamped = json.rfind("{\"t\":", 0) == 0;  // already time-stamped (buffered portfolio replay)
    const bool keyframe = !stamped && server::message_type(json) == "board";  // snapshots are never buffered
    std::lock_guard<std::mutex> lk(m_);
    if (stamped) {
      w_.write_line(json);
    } else {
      std::ostringstream t;
      t << std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
      w_.write_line("{\"t\":" + t.str() + "," + json.substr(1));
    }
    if (keyframe) w_.end_frame();  // the snapshot is a frame of its own: a reader can start from it
  }
  bool wants_transient() const override { return false; }

 private:
  server::ReplayWriter w_;
  std::chrono::steady_clock::time_point t0_;
  std::mutex m_;
};

nlohmann::json items_json(const model::Board& b, const route::RouteResult& res) {
  // New copper for the KiCad plugin: layer and net by name, coordinates in nm.
  nlohmann::json it{{"tracks", nlohmann::json::array()}, {"vias", nlohmann::json::array()}};
  for (const auto& t : res.tracks)
    it["tracks"].push_back({{"start", {t.a.x, t.a.y}}, {"end", {t.b.x, t.b.y}}, {"width", t.width}, {"layer", b.copper_name(t.layer)},
                            {"net", b.nets[static_cast<std::size_t>(t.net)].name}});
  for (const auto& v : res.vias)
    it["vias"].push_back({{"position", {v.pos.x, v.pos.y}}, {"diameter", v.size}, {"drill", v.drill}, {"top", b.copper_name(v.layer_top)},
                          {"bottom", b.copper_name(v.layer_bottom)}, {"net", b.nets[static_cast<std::size_t>(v.net)].name}});
  return it;
}

// Work profile (doc 10 §2, D88), per phase and in total.
nlohmann::json work_json(const route::WorkProfile& w) {
  auto counts = [](const route::WorkCounts& c) {
    return nlohmann::json{{"expansions", c.expansions}, {"flood_cells", c.flood_cells}, {"searches", c.searches},
                          {"cell_checks", c.cell_checks}, {"fixed_checks", c.fixed_checks}, {"field_cells", c.field_cells},
                          {"fields", c.fields},         {"commits", c.commits},         {"rips", c.rips}};
  };
  nlohmann::json j;
  for (int p = 0; p < route::kWorkPhases; ++p) j[route::work_phase_name(static_cast<route::WorkPhase>(p))] = counts(w.phase[static_cast<std::size_t>(p)]);
  j["total"] = counts(w.total());
  return j;
}

// KiCad reads a board's rules (net classes, custom rules) from the project files beside it, so `route -o OUT` copies the input's
// .kicad_pro and .kicad_dru to OUT's name when OUT has none (never over existing ones; not for temporary outputs).
void copy_project_files(const std::string& in, const std::string& out) {
  namespace fs = std::filesystem;
  if (out.empty() || fs::path(out).extension() != ".kicad_pcb") return;
  std::error_code ec;
  if (fs::equivalent(in, out, ec)) return;
  for (const char* ext : {".kicad_pro", ".kicad_dru"}) {
    const fs::path src = fs::path(in).replace_extension(ext), dst = fs::path(out).replace_extension(ext);
    if (fs::exists(src, ec) && !fs::exists(dst, ec)) fs::copy_file(src, dst, ec);
  }
}
}  // namespace

std::vector<route::BusGroup> resolve_buses(const model::Board& b, const model::DesignRules& rules, const std::vector<std::string>& specs,
                                           bool detect, double skew_mm, std::vector<std::string>* notes) {
  std::vector<route::BusGroup> out;
  std::vector<int> owner(b.nets.size(), -1);
  auto claim = [&](const route::BusGroup& g) {
    for (const auto n : g.members)
      if (owner[static_cast<std::size_t>(n)] < 0) owner[static_cast<std::size_t>(n)] = static_cast<int>(out.size());
  };
  for (const auto& spec : specs) {
    auto g = route::bus_from_option(b, spec);
    for (const auto n : g.members)
      if (owner[static_cast<std::size_t>(n)] >= 0 && notes)
        notes->push_back("warning: net " + b.nets[static_cast<std::size_t>(n)].name + " is in bus " + out[static_cast<std::size_t>(owner[static_cast<std::size_t>(n)])].name +
                         " and " + g.name + "; it is routed with " + out[static_cast<std::size_t>(owner[static_cast<std::size_t>(n)])].name);
    claim(g);
    out.push_back(std::move(g));
  }
  if (detect)
    for (auto& g : route::detect_buses(b)) {
      if (std::any_of(g.members.begin(), g.members.end(), [&](model::NetId n) { return owner[static_cast<std::size_t>(n)] >= 0; })) continue;
      claim(g);
      out.push_back(std::move(g));
    }
  const drc::RuleEngine re(b, rules);
  for (auto& g : out) {
    if (const auto s = route::bus_rule_skew(re, g)) {
      g.skew_limit = *s;
      g.skew_source = "rule";
    } else if (g.source == "option" && skew_mm > 0) {
      g.skew_limit = static_cast<Coord>(skew_mm * 1e6);
      g.skew_source = "option";
    }
  }
  return out;
}

nlohmann::json bus_report(const model::Board& b, const model::DesignRules& rules, const std::vector<std::uint8_t>& joined, const route::BusGroup& g,
                          std::string* line) {
  const auto st = route::measure_bus(b, route::via_heights(b, rules), b.tracks, b.arcs, b.vias, joined, g);
  auto layer_names = [&](model::LayerMask m) {
    nlohmann::json a = nlohmann::json::array();
    for (int l = 0; l < b.copper_count(); ++l)
      if (m & model::layer_bit(l)) a.push_back(b.copper_name(l));
    return a;
  };
  nlohmann::json members = nlohmann::json::array();
  for (const auto& m : st.members)
    members.push_back({{"net", b.nets[static_cast<std::size_t>(m.net)].name}, {"routed", m.routed}, {"followed", m.followed},
                       {"length_mm", m.length / 1e6}, {"via_length_mm", m.via_length / 1e6}, {"vias", m.vias}, {"layers", layer_names(m.layers)}});
  nlohmann::json j{{"name", g.name}, {"source", g.source}, {"members", members}, {"nets", st.members.size()}, {"routed", st.routed},
                   {"followed", st.followed}, {"left", st.left}, {"reference_vias", st.ref_vias}, {"reference_layers", layer_names(st.ref_layers)},
                   {"vias_min", st.vias_min}, {"vias_max", st.vias_max}, {"length_min_mm", st.length_min / 1e6},
                   {"length_max_mm", st.length_max / 1e6}, {"skew_mm", st.skew() / 1e6}};
  // Within the limit only when every member is routed: an unrouted member has no length to compare.
  const bool all = st.routed == static_cast<int>(st.members.size());
  if (g.skew_limit > 0) {
    j["skew_limit_mm"] = nm_to_mm(g.skew_limit);
    j["skew_source"] = g.skew_source;
    j["within_skew"] = all && st.skew() <= static_cast<double>(g.skew_limit);
  } else {
    j["skew_limit_mm"] = nullptr;
    j["within_skew"] = nullptr;
  }
  if (line) {
    *line = fmt("%s (%s): %d/%zu nets routed, %d on the bus's layers, %d left the bus, vias %d-%d, length %.2f-%.2f mm, skew %.3f mm", g.name.c_str(),
                g.source.c_str(), st.routed, st.members.size(), st.followed, st.left, st.vias_min, st.vias_max, st.length_min / 1e6, st.length_max / 1e6,
                st.skew() / 1e6);
    if (g.skew_limit > 0)
      *line += fmt(" (limit %.3f mm from the %s: %s)", nm_to_mm(g.skew_limit), g.skew_source.c_str(),
                   !all ? "not all routed" : st.skew() <= static_cast<double>(g.skew_limit) ? "within" : "OVER");
  }
  return j;
}

int default_gpu_device(bool use_gpu) {
  if (!use_gpu) return -1;
  const auto devs = gpu::list_devices();
  return devs.empty() ? -1 : devs.front().index;
}

RouteJobResult run_route_job(RouteJob job) {
  const auto t_job = std::chrono::steady_clock::now();
  auto log = [&](const std::string& line) {
    live::log(line);
    if (job.log) job.log(line);
  };
  auto& opt = job.opt;
  // --time-total (D186): one deadline for the job. `cap` gives a stage at most what is left of it.
  const auto job_t0 = std::chrono::steady_clock::now();
  auto total_left = [&] { return job.time_total_s - std::chrono::duration<double>(std::chrono::steady_clock::now() - job_t0).count(); };
  auto cap = [&](double s) { return job.time_total_s > 0 ? std::min(s, total_left()) : s; };
  constexpr double kMinStage = 1.0;  // seconds: a stage with less than this left is skipped
  if (job.time_total_s < 0) throw std::invalid_argument("--time-total: expected seconds (> 0), or 0 for off");
  if (!(job.rescue_share > 0 && job.rescue_share <= 1)) throw std::invalid_argument("--rescue-share: expected a fraction in (0, 1]");
  if (job.time_total_s > 0) opt.time_limit_s = job.time_total_s * (job.rescue && !opt.relax ? job.rescue_share : 1.0);
  // The live page (core/live.hpp): what this job is and where it is.
  live::field("board", job.in);
  if (!job.out.empty()) live::field("output", job.out);
  live::field("budget", (opt.work_budget > 0 ? fmt("%ld work, ", opt.work_budget) : std::string()) +
                            (job.time_total_s > 0 ? fmt("--time-total %.0f s (plain run %.0f s), ", job.time_total_s, opt.time_limit_s)
                                                  : fmt("--time %.0f s, ", opt.time_limit_s)) +
                            fmt("%d thread%s", job.threads, job.threads == 1 ? "" : "s") + (opt.relax ? ", relax" : ""));
  if (job.view) live::field("viewer port", std::to_string(job.view_port));
  live::field("stage", "reading the board");
  auto lb = io::read_board_file(job.in);
  if (job.reroute) {
    // Strip the unlocked tracks and vias from the document and read it again (the editor changes the document,
    // not the model).
    int removed = 0;
    {
      io::BoardEditor ed(lb, opt.seed);
      for (std::size_t i = 0; i < lb.board.tracks.size(); ++i)
        if (!lb.board.tracks[i].locked) ed.remove_track(i), ++removed;
      for (std::size_t i = 0; i < lb.board.vias.size(); ++i)
        if (!lb.board.vias[i].locked) ed.remove_via(i), ++removed;
      const std::string tmp = (job.out.empty() ? (std::filesystem::temp_directory_path() / "tracemaker-reroute.kicad_pcb").string() : job.out + ".reroute-tmp.kicad_pcb");
      ed.save(tmp);
      lb = io::read_board_file(tmp);
      std::filesystem::remove(tmp);
    }
    log(fmt("reroute: %d unlocked tracks and vias removed", removed));
  }
  // The document after edits, parsed again, so the model and the node ids match what will be written.
  auto reparse = [&] {
    lb.doc = sexpr::Document::parse(lb.doc.write());
    lb.board = io::read_board(lb.doc);
  };
  if (job.copper_layers > 0 && job.copper_layers != lb.board.copper_count()) {
    const int had = lb.board.copper_count();
    std::string why;
    std::vector<std::string> notes;
    io::BoardEditor ed(lb, opt.seed);
    if (!ed.set_copper_layer_count(job.copper_layers, &why, &notes))
      throw std::invalid_argument(fmt("--copper-layers %d: %s", job.copper_layers, why.c_str()));
    reparse();
    log(fmt("copper layers: %d -> %d", had, lb.board.copper_count()));
    for (const auto& n : notes) log("  " + n);
  }
  if (!job.no_tracks_on.empty() || !job.layer_costs.empty()) {
    const auto& bd = lb.board;
    const auto lim = route::layer_limits(bd, job.no_tracks_on, job.layer_costs);
    opt.no_track_layers = lim.no_track_layers;
    opt.layer_cost_pm = lim.layer_cost_pm;
    std::string names;
    int stranded = 0;  // pads with a net whose copper lies only on layers without tracks
    for (int l = 0; l < bd.copper_count(); ++l)
      if (lim.no_track_layers & model::layer_bit(l)) names += (names.empty() ? "" : ", ") + bd.copper_name(l);
    for (const auto& p : bd.pads) stranded += p.net != 0 && p.copper != 0 && (p.copper & ~lim.no_track_layers) == 0;
    if (!names.empty()) log("no new tracks on: " + names);
    for (int l = 0; l < bd.copper_count() && !lim.layer_cost_pm.empty(); ++l)
      if (lim.layer_cost_pm[static_cast<std::size_t>(l)] != 1000)
        log(fmt("track cost on %s: x%.3g", bd.copper_name(l).c_str(), lim.layer_cost_pm[static_cast<std::size_t>(l)] / 1000.0));
    if (stranded) log(fmt("warning: %d pads lie only on layers that take no tracks; their connections stay unrouted", stranded));
  }
  if (!job.layer_dir.empty() || !job.layer_diag_pen.empty()) {
    const auto& bd = lb.board;
    const auto ld = route::layer_directions(bd, job.layer_dir, job.layer_diag_pen);
    for (const auto& w : ld.warnings) log("warning: " + w);
    opt.layer_dir = ld.dir;
    opt.layer_diag_pen = ld.diag_pen;
    if (!ld.dir.empty()) {
      std::string t;
      for (int l = 0; l < bd.copper_count(); ++l) {
        const auto d = ld.dir[static_cast<std::size_t>(l)];
        t += fmt("%s%s %s", t.empty() ? "" : ", ", bd.copper_name(l).c_str(), d == route::kLayerDirHorizontal ? "horizontal" : d == route::kLayerDirVertical ? "vertical" : "none");
      }
      const double pen = opt.layer_dir_pen == -1.0 ? 0.3 : std::abs(opt.layer_dir_pen);
      log(fmt("preferred directions: %s (%.3g pitches per step against them)", t.c_str(), pen));
      if (opt.layer_dir_pen == 0) log("warning: --layer-dir has no effect with --layer-dir-pen 0");
      if (opt.layer_dir_swap) log("warning: --layer-dir-swap has no effect with --layer-dir (the directions are named per layer)");
    }
    for (int l = 0; l < bd.copper_count() && !ld.diag_pen.empty(); ++l)
      if (ld.diag_pen[static_cast<std::size_t>(l)] > 0) log(fmt("45-degree steps on %s: +%.3g pitches each", bd.copper_name(l).c_str(), ld.diag_pen[static_cast<std::size_t>(l)]));
  }
  auto rules = io::read_design_rules(job.in);  // component rules may add net classes (in memory only)
  if (!job.fab_preset.empty()) {
    const auto* fp = drc::find_fab_preset(job.fab_preset);
    if (!fp) {
      std::string valid;
      for (const auto& p : drc::all_fab_presets()) valid += (valid.empty() ? "" : ", ") + p.id;
      throw std::invalid_argument("--fab-preset: unknown preset '" + job.fab_preset + "' (valid: " + valid + ")");
    }
    rules = drc::apply_fab_preset(rules, *fp);
    log(fmt("fab preset: %s (%s) -> track >= %.3f mm, clear >= %.3f mm, via >= %.3f/%.3f mm",
            fp->id.c_str(), fp->name.c_str(), nm_to_mm(fp->min_track_width), nm_to_mm(fp->min_clearance),
            nm_to_mm(fp->min_via_diameter), nm_to_mm(fp->min_via_drill)));
  }
  nlohmann::json fit_summary;
  if (job.fit_rules || !job.fit_rules_from.empty()) {
    drc::FitOptions fo;
    fo.clearance_floor = static_cast<Coord>(std::llround(job.fit_clearance_floor_mm * 1e6));
    fo.edge_floor = static_cast<Coord>(std::llround(job.fit_edge_floor_mm * 1e6));
    std::optional<model::Board> fit_ref;
    if (!job.fit_rules_from.empty()) fit_ref = io::read_board_file(job.fit_rules_from).board;
    const auto fit = fit_ref ? drc::fit_rules(*fit_ref, rules, fo) : drc::fit_rules(lb.board, rules, fo);
    fit_summary = {{"reference", job.fit_rules_from.empty() ? job.in : job.fit_rules_from}, {"violations", fit.violations}, {"changes", nlohmann::json::array()}};
    for (const auto& c : fit.changes) {
      fit_summary["changes"].push_back({{"rule", c.rule}, {"from_mm", nm_to_mm(c.from)}, {"to_mm", nm_to_mm(c.to)}, {"evidence", c.evidence}, {"note", c.note}});
      log(fmt("rule fit: %s %.4g mm -> %.4g mm (%d %s)", c.rule.c_str(), nm_to_mm(c.from), nm_to_mm(c.to), c.evidence, c.note.empty() ? "violations on the reference" : c.note.c_str()));
    }
    // Mask openings the board's own pads already bridge (route/obstacles.hpp, set_soft_bridged_masks).
    const route::Obstacles fit_obs(lb.board, rules);
    if (const int bridged = fit_obs.bridged_mask_openings(); bridged > 0) {
      opt.soft_bridged_masks = true;
      fit_summary["bridged_mask_openings"] = bridged;
      log(fmt("rule fit: %d pad solder-mask openings already expose another net's pad: they no longer keep tracks out (KiCad reports solder_mask_bridge there, as on the board itself)", bridged));
    }
    // Pad openings the reference's own tracks run through (route/obstacles.hpp, set_soft_pad_masks); a few are slips, not a practice.
    if (const int crossed = [&] { model::Board rb = fit_ref ? *fit_ref : lb.board; return route::Obstacles(rb, rules).mask_openings_over_tracks(); }(); crossed >= fo.min_evidence) {
      opt.soft_pad_masks = true;
      fit_summary["mask_openings_over_tracks"] = crossed;
      log(fmt("rule fit: %d pad solder-mask openings have another net's track or via in them on the reference: pad openings no longer keep tracks out (KiCad reports solder_mask_bridge there, as on the reference)", crossed));
    }
    // Openings drawn as graphics over pads (solder jumpers; doc 05 §48, D127): the existing --soft-mask-graphics, turned on by the evidence.
    if (const int drawn = fit_obs.mask_graphics_over_pads(); drawn > 0 && !opt.soft_mask_graphics) {
      opt.soft_mask_graphics = true;
      fit_summary["mask_graphics_over_pads"] = drawn;
      log(fmt("rule fit: %d solder-mask openings drawn as graphics lie over pads: mask graphics no longer keep tracks out (--soft-mask-graphics)", drawn));
    }
    if (fit.changes.empty() && !opt.soft_bridged_masks && !opt.soft_mask_graphics && !opt.soft_pad_masks) log("rule fit: the reference's copper breaks none of the fitted rules; nothing relaxed");
    else if (!fit.changes.empty()) log(fmt("rule fit: %zu values relaxed; the output breaks the board's stated rules where they were (KiCad's DRC will report it)", fit.changes.size()));
  }
  // Zones without a fill (a generated board, or one saved before filling; doc 05 §54): left unfilled, the router does not see the planes,
  // so a plane net's pads are joined by tracks round the board (1,773 mm of GND and +54V track, some on the other net's plane layer, on
  // a 1,194-connection WholeBoard board) and fine-pitch escapes fight them. Filled in memory as KiCad will fill them and routed with soft
  // zones, the pads drop a via into their plane. The output keeps the zones as written: KiCad fills them.
  // Zones without a fill (doc 05 §54) or with saved fills from KiCad (issue #98): filled in memory as KiCad will fill them
  // (when unfilled) and routed with soft zones, so plane nets drop vias into their planes and other nets route through.
  // Zones that already had saved fills in the input are refilled for the final copper before writing.
  std::vector<std::size_t> saved_filled;
  if (job.fill_planes) {
    std::vector<std::size_t> empty;
    for (std::size_t i = 0; i < lb.board.zones.size(); ++i) {
      const auto& z = lb.board.zones[i];
      if (z.rule_area || z.teardrop || z.net <= 0 || z.copper == 0) continue;
      if (z.fills.empty()) empty.push_back(i);
      else saved_filled.push_back(i);
    }
    if (!empty.empty()) {
      const auto filled = drc::refill_zones(lb.board, rules);
      for (const auto& w : filled.warnings) log("warning: " + w);
      for (const std::size_t i : empty) {
        lb.board.zones[i].fills = filled.board.zones[i].fills;
        double area = 0;
        for (const auto& [l, ring] : lb.board.zones[i].fills) area += std::abs(geom::area(ring));
        const auto& z = lb.board.zones[i];
        log(fmt("planes: zone %s (%s on %s) has no fill: filled in memory for routing, %.0f mm2", z.name.empty() ? "(unnamed)" : z.name.c_str(),
                lb.board.nets[static_cast<std::size_t>(z.net)].name.c_str(), z.layers.empty() ? "?" : z.layers.front().c_str(), area / 1e12));
      }
      if (!opt.soft_zones) log("planes: zone fills are soft for this run (--soft-zones): plane nets drop vias into their planes, other nets route through");
      opt.soft_zones = true;
    }
    if (!saved_filled.empty()) {
      for (const std::size_t i : saved_filled) {
        const auto& z = lb.board.zones[i];
        log(fmt("planes: zone %s (%s on %s) has a saved fill: treating as soft for routing (will refill afterwards; --no-fill-planes keeps it fixed)",
                z.name.empty() ? "(unnamed)" : z.name.c_str(), lb.board.nets[static_cast<std::size_t>(z.net)].name.c_str(),
                z.layers.empty() ? "?" : z.layers.front().c_str()));
      }
      if (!opt.soft_zones) log("planes: zone fills are soft for this run (--soft-zones): plane nets drop vias into their planes, other nets route through");
      opt.soft_zones = true;
    }
  } else if (!opt.soft_zones) {
    for (const auto& z : lb.board.zones) {
      if (z.rule_area || z.teardrop || z.net <= 0 || z.copper == 0 || z.fills.empty()) continue;
      log(fmt("warning: zone %s (%s on %s) has a saved fill: fixed copper for this run; remove --no-fill-planes or pass --soft-zones to route through it",
              z.name.empty() ? "(unnamed)" : z.name.c_str(), lb.board.nets[static_cast<std::size_t>(z.net)].name.c_str(),
              z.layers.empty() ? "?" : z.layers.front().c_str()));
    }
  }
  // Generated pours (doc 05 §53): added to the document (so they are written), filled in memory for the router, routed with soft
  // zones. Their fills in the output are redone for the final copper before writing.
  std::vector<std::pair<std::size_t, passes::PourPlan>> pours;  // (index in lb.board.zones, plan)
  if (!job.pours.empty()) {
    std::vector<std::string> notes;
    auto plans = passes::plan_pours(lb.board, rules, job.pours, &notes);
    for (const auto& n : notes) log(n);
    if (!plans.empty()) {
      io::BoardEditor ed(lb, opt.seed ^ 0x9047u);
      for (auto& p : plans) {
        p.zone.uuid = ed.next_uuid();
        ed.add_zone(p.zone);
      }
      reparse();
      const auto filled = drc::refill_zones(lb.board, rules);
      for (auto& p : plans)
        for (std::size_t i = 0; i < lb.board.zones.size(); ++i)
          if (lb.board.zones[i].uuid == p.zone.uuid) {
            lb.board.zones[i].fills = filled.board.zones[i].fills;
            double area = 0;
            for (const auto& [l, ring] : filled.board.zones[i].fills) area += std::abs(geom::area(ring));
            log(fmt("pour: %s, %.0f mm2 filled before routing", p.reason.c_str(), area / 1e12));
            pours.emplace_back(i, std::move(p));
          }
      if (!opt.soft_zones) log("pour: zone fills are soft for this run (--soft-zones), so other nets route through the pour");
      opt.soft_zones = true;
    }
  }
  if (opt.via_in_pad && (rules.minimums.via_diameter <= 0 || rules.minimums.through_hole_diameter <= 0))
    log("warning: --via-in-pad: the board's minimum via diameter or drill could not be read, so no via in pad is placed");
  const std::string name = std::filesystem::path(job.in).filename().string();
  RouteJobResult out;
  std::unique_ptr<server::ViewerServer> server;
  if (job.view) {
    server::ServerOptions so;
    so.host = job.view_host.empty() ? server::default_host() : job.view_host;
    so.port = static_cast<std::uint16_t>(job.view_port);
    so.token = job.view_token;
    so.allow_open = job.view_insecure;
    so.embed = job.view_embed;
    server = std::make_unique<server::ViewerServer>(so);
    server->publish(server::board_snapshot_json(lb.board, name, job.view_freeze));
    out.viewer_url = server->url();
    log("live view: " + out.viewer_url);
    if (const auto notice = server->notice(); !notice.empty()) log("warning: " + notice);
    opt.sink = server.get();
  }
  std::unique_ptr<FileSink> recorder;
  if (!job.record.empty() && !job.view) {
    recorder = std::make_unique<FileSink>(job.record);
    recorder->publish(server::board_snapshot_json(lb.board, name));
    opt.sink = recorder.get();
    opt.buffer_events = true;
  }
  // Footprints against datasheet land patterns (issue #5, doc 05 §43): before anything is routed, because a wrong footprint makes the routing worthless.
  nlohmann::json footprint_summary;
  if (!job.footprint_refs.empty()) {
    auto lib = analysis::load_references(job.footprint_refs, job.footprint_trusted);
    lib.trusted.trust_all = job.footprint_trust_all;
    const auto fr = analysis::check_footprints(lb.board, lib, job.footprint_opt);
    log(fmt("footprint check: %d footprints against %d datasheet references", fr.checked, fr.references));
    for (const auto& l : analysis::footprint_check_lines(fr, false)) log("  " + l);
    footprint_summary = analysis::footprint_check_json(lb.board, fr);
    auto& fps = footprint_summary["footprints"];
    fps.erase(std::remove_if(fps.begin(), fps.end(), [](const nlohmann::json& f) { return f["issues"].empty(); }), fps.end());  // only what has something to say
    if (opt.sink) opt.sink->publish(analysis::footprint_check_message(fr));
    if (fr.errors > 0 && !job.footprint_warn_only)
      throw std::runtime_error(fmt("footprint check: %d error%s; fix the footprints, or route anyway with --footprint-warn-only", fr.errors, fr.errors == 1 ? "" : "s"));
  }
  // Knowledge base (failure memory T3): earlier failures on this board go first; variant choice by bandit.
  std::unique_ptr<learn::KnowledgeBase> kb;
  if (!job.kb_path.empty()) {
    kb = std::make_unique<learn::KnowledgeBase>(job.kb_path);
    if (!kb->ok()) kb.reset();
  }
  int conn_estimate = 0;
  for (const auto& n : lb.board.nets) conn_estimate += !n.name.empty();
  const auto feat = learn::features_of(lb.board, lb.doc.text(), conn_estimate);
  if (kb) {
    for (const auto& f : kb->failed_connections(feat.hash)) opt.priority.emplace_back(f.pad_a, f.pad_b);
    if (!opt.priority.empty()) log(fmt("knowledge base: %zu connections that failed before are routed first", opt.priority.size()));
  }
  // Component rules (doc 15 §5.5): generated keep-outs are added to an in-memory copy of the board the router
  // sees; the output is written from the original document, so the user's board never gains them.
  const crules::Mode cr_mode = crules::parse_mode(job.component_rules);
  // After-route passes (doc 05 §39): what the options and the component rules ask of them.
  // --stitch-vias: a comma list of planes, return, islands (doc 18 §23 H6); all = planes,return.
  bool stitch_planes = false, stitch_return = false, stitch_islands = false;
  if (!job.stitch_vias.empty()) {
    std::size_t at = 0;
    while (at <= job.stitch_vias.size()) {
      const std::size_t comma = std::min(job.stitch_vias.find(',', at), job.stitch_vias.size());
      const std::string w = job.stitch_vias.substr(at, comma - at);
      if (w == "planes") stitch_planes = true;
      else if (w == "return") stitch_return = true;
      else if (w == "islands") stitch_islands = true;
      else if (w == "all") stitch_planes = stitch_return = true;
      else throw std::invalid_argument("--stitch-vias: expected a comma list of planes, return, islands or all, got '" + job.stitch_vias + "'");
      at = comma + 1;
    }
  }
  std::vector<passes::WidenOptions::Target> widen_targets;
  std::vector<passes::StitchOptions::ReturnNet> stitch_returns;
  if (job.power_width_mm < 0 || job.power_width_mm > 20) throw std::invalid_argument("--power-width: expected a width in millimetres (0 to 20)");
  if (job.power_width_mm > 0) job.widen_power = true;  // routed wide first, then topped up where room is left
  if (job.max_neck_mm < 0) throw std::invalid_argument("--max-neck-mm: expected a length >= 0");
  if (job.max_neck_mm > 0) job.widen_power = true;     // neck-down max-length runs through widen_tracks()
  // "PATTERN=VALUE": the nets whose name matches the pattern (KiCad wildcards), and the text after the last '='.
  auto pattern_nets = [&](const std::string& opt_name, const std::string& entry, std::string& value) {
    const auto eq = entry.rfind('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 == entry.size()) throw std::invalid_argument(opt_name + ": expected PATTERN=VALUE, got '" + entry + "'");
    value = entry.substr(eq + 1);
    std::vector<model::NetId> nets;
    for (const auto& n : lb.board.nets)
      if (n.id > 0 && !n.name.empty() && model::wildcard_match(entry.substr(0, eq), n.name)) nets.push_back(n.id);
    if (nets.empty()) log("warning: " + opt_name + " " + entry + " matches no net");
    return nets;
  };
  for (const auto& e : job.widen_nets) {
    std::string v;
    const auto nets = pattern_nets("--widen-net", e, v);
    char* end = nullptr;
    const double mm = std::strtod(v.c_str(), &end);
    if (end == v.c_str() || *end != '\0' || !(mm > 0) || mm > 100) throw std::invalid_argument("--widen-net: bad width in '" + e + "' (millimetres)");
    for (const auto n : nets) widen_targets.push_back({n, static_cast<Coord>(std::llround(mm * 1e6)), "option"});
  }
  nlohmann::json rf_summary;
  if (!job.rf_nets.empty()) {
    // RF nets (doc 18 §23 H4/H8, D202). The rules are the router's own (KiCad's DRC still judges the board by its .kicad_dru).
    std::vector<std::string> rf;
    for (const auto& n : lb.board.nets) {
      if (n.id <= 0 || n.name.empty()) continue;
      bool on = false;
      if (job.rf_nets == "auto") {
        on = model::rf_class_name(rules.class_for(n.name).name);
      } else {
        std::size_t at = 0;
        while (!on && at <= job.rf_nets.size()) {
          const std::size_t comma = std::min(job.rf_nets.find(',', at), job.rf_nets.size());
          on = model::wildcard_match(job.rf_nets.substr(at, comma - at), n.name);
          at = comma + 1;
        }
      }
      if (on) rf.push_back(n.name);
    }
    if (rf.empty()) log("warning: --rf-nets " + job.rf_nets + " matches no net");
    std::string cond;
    for (const auto& n : rf) {
      std::string q;
      for (char ch : n) q += ch == '\'' ? std::string("\\'") : std::string(1, ch);
      cond += (cond.empty() ? "" : " || ") + std::string("A.NetName == '") + q + "'";
    }
    if (!rf.empty()) {
      model::CustomRule no_via{"rf-nets: no vias", cond, "", "error", {}};
      no_via.constraints.push_back({"disallow", std::nullopt, std::nullopt, std::nullopt, {"via"}});
      opt.extra_rules.push_back(no_via);
      model::CustomRule no_inner{"rf-nets: outer layers only", cond, "inner", "error", {}};
      no_inner.constraints.push_back({"disallow", std::nullopt, std::nullopt, std::nullopt, {"track"}});
      opt.extra_rules.push_back(no_inner);
      for (const auto& n : rf) {
        if (std::find(opt.no_neck_nets.begin(), opt.no_neck_nets.end(), n) == opt.no_neck_nets.end()) opt.no_neck_nets.push_back(n);
        if (std::find(opt.first_nets.begin(), opt.first_nets.end(), n) == opt.first_nets.end()) opt.first_nets.push_back(n);
      }
    }
    std::string names;
    for (const auto& n : rf) names += (names.empty() ? "" : ", ") + n;
    log(fmt("rf nets: %zu (%s): routed first, at class width, no vias, outer layers only", rf.size(), names.c_str()));
    rf_summary = {{"spec", job.rf_nets}, {"nets", rf}};
  }
  nlohmann::json lanes_summary;
  if (job.thermal_lanes) {
    auto tl = passes::thermal_lanes(lb.board, rules);
    opt.extra_zones.insert(opt.extra_zones.end(), std::make_move_iterator(tl.zones.begin()), std::make_move_iterator(tl.zones.end()));
    opt.extra_rules.insert(opt.extra_rules.end(), tl.rules.begin(), tl.rules.end());
    log(fmt("thermal lanes: %d pads in thermal-relief pours keep %d spoke corridor%s free of other nets (%d corridors)", tl.pads, tl.per_pad,
            tl.per_pad == 1 ? "" : "s", tl.corridors));
    lanes_summary = {{"pads", tl.pads}, {"corridors", tl.corridors}, {"per_pad", tl.per_pad}};
  }
  if (job.temp_rise_c <= 0 || job.temp_rise_c > 100) throw std::invalid_argument("--temp-rise-c: expected 0 < C <= 100");
  if (job.via_current_a <= 0) throw std::invalid_argument("--via-current-a: expected > 0");
  if (job.crosstalk_max_mm < 0) throw std::invalid_argument("--crosstalk-max-mm: expected >= 0");
  std::map<model::NetId, double> net_current_map;
  if (!job.net_currents.empty()) {
    const double oz = passes::board_copper_oz(lb.board, 0);
    const bool inner_only = lb.board.copper_count() > 2;
    for (const auto& e : job.net_currents) {
      const auto spec = passes::parse_net_current_spec(e);
      bool any = false;
      for (const auto& n : lb.board.nets) {
        if (n.id <= 0 || !model::pattern_match(spec.pattern, n.name)) continue;
        any = true;
        auto& cur = net_current_map[n.id];
        if (spec.amps > cur) cur = spec.amps;
      }
      if (!any) throw std::invalid_argument("--net-current: no net on the board matches '" + spec.pattern + "'");
    }
    for (const auto& [nid, amps] : net_current_map) {
      const Coord w = passes::ipc2221_trace_width(amps, oz, job.temp_rise_c, inner_only);
      widen_targets.push_back({nid, w, fmt("IPC-2221 (%.2g A)", amps)});
      log(fmt("power sizing: %s (%.2g A, %.2g oz, +%.0f C) -> %.3f mm",
              lb.board.nets[static_cast<std::size_t>(nid)].name.c_str(), amps, oz, job.temp_rise_c, nm_to_mm(w)));
    }
    job.widen_power = true;
  }
  if (stitch_return)
    for (const auto& e : job.stitch_returns) {
      std::string v;
      const auto nets = pattern_nets("--stitch-return", e, v);
      const model::NetId plane = lb.board.net_by_name(v);
      if (plane == 0) throw std::invalid_argument("--stitch-return: no net named '" + v + "'");
      const double mm = job.stitch_distance_mm > 0 ? job.stitch_distance_mm : crules::builtin_catalogue().stitch_via_within_mm;
      for (const auto n : nets)
        if (n != plane) stitch_returns.push_back({n, plane, static_cast<Coord>(mm * 1e6), "option"});
    }
  model::Board with_rules;
  nlohmann::json cr_classes = nlohmann::json::array();
  const model::Board* route_board = &lb.board;
  if (cr_mode == crules::Mode::Off && !job.rules_override.empty()) {
    crules::load_overrides_file(job.rules_override, crules::builtin_catalogue());  // still validated: a broken file is an error
    log("warning: --rules-override " + job.rules_override + " has no effect with --component-rules off");
  }
  if (cr_mode != crules::Mode::Off) {
    const auto& cat = crules::builtin_catalogue();
    const auto& plib = crules::builtin_part_library();
    crules::Overrides ov;
    if (!job.rules_override.empty()) ov = crules::load_overrides_file(job.rules_override, cat);
    std::vector<crules::PartMatch> part_matches;
    const auto cr_board = crules::enrich_board_pins(lb.board, plib, &part_matches);
    const auto det = crules::detect(cr_board, cat, job.rules_override.empty() ? nullptr : &ov);
    if (!part_matches.empty()) {
      int enriched_pins = 0;
      for (const auto& pm : part_matches) enriched_pins += pm.pins_enriched;
      log(fmt("part library: matched %zu footprint(s)%s", part_matches.size(),
              enriched_pins > 0 ? fmt(", enriched %d missing pin name(s)", enriched_pins).c_str() : ""));
    }
    if (!job.rules_override.empty()) {
      log(fmt("component rules: %zu user override(s) from %s", det.override_entries.size(), job.rules_override.c_str()));
      for (const auto& u : det.override_unused) log("  warning: override matched nothing: " + u);
    }
    std::vector<std::string> skipped;
    auto kos = crules::generate_keepouts(cr_board, cat, det, &skipped);
    for (auto& pk : crules::generate_part_keepouts(cr_board, plib)) kos.push_back(std::move(pk));
    log(fmt("component rules (%s): %zu instance(s), %zu generated keep-out(s)%s", job.component_rules.c_str(), det.instances.size(), kos.size(),
            cr_mode == crules::Mode::On ? "" : " (not applied: use --component-rules on)"));
    for (const auto& s : skipped) log("  keep-out not generated: " + s);
    // Events for the viewer and recordings (rule 7, doc 15 §7): what was detected and the keep-out polygons (nm).
    if (opt.sink) {
      for (const auto& in : det.instances)
        opt.sink->publish(nlohmann::json{{"type", "crules.detected"},
                                         {"category", cat.categories[static_cast<std::size_t>(in.category)].id},
                                         {"anchor", lb.board.footprints[static_cast<std::size_t>(in.anchor)].reference},
                                         {"confidence", in.confidence}}
                              .dump());
      for (const auto& k : kos) {
        nlohmann::json poly = nlohmann::json::array();
        for (const auto& q : k.zone.outline.front()) poly.push_back({q.x, q.y});
        opt.sink->publish(nlohmann::json{{"type", "crules.keepout"}, {"name", k.zone.name}, {"layers", k.zone.layers},
                                         {"applied", cr_mode == crules::Mode::On}, {"polygon", poly}}
                              .dump());
      }
    }
    // Net classes from impedance and width rules (P5, doc 15 §16): reported in every mode, used by the router with
    // --component-rules on.
    {
      const auto ev = crules::evaluate(lb.board, &rules, cat, det, cr_mode);
      const auto sc = crules::synthetic_net_classes(lb.board, rules, cat, det, ev);
      for (const auto& c : sc) {
        std::string nets;
        for (const auto n : c.nets) nets += (nets.empty() ? "" : ", ") + lb.board.nets[static_cast<std::size_t>(n)].name;
        log("  net class " + c.cls.name + " (" + c.rule + "): " + c.detail + "; nets " + nets + (cr_mode == crules::Mode::On ? "" : " (not applied: use --component-rules on)"));
        nlohmann::json nj = nlohmann::json::array();
        for (const auto n : c.nets) nj.push_back(lb.board.nets[static_cast<std::size_t>(n)].name);
        cr_classes.push_back({{"name", c.cls.name}, {"rule", c.rule}, {"track_width_mm", nm_to_mm(c.cls.track_width)},
                              {"diff_pair_gap_mm", c.cls.has_diff_pair_gap ? nm_to_mm(c.cls.diff_pair_gap) : 0.0}, {"nets", nj},
                              {"detail", c.detail}, {"applied", cr_mode == crules::Mode::On}});
      }
      if (cr_mode == crules::Mode::On && !sc.empty()) rules = crules::with_synthetic_classes(lb.board, std::move(rules), sc);
      // --widen-power: a width a width_for_current rule computed is a target in every mode (impedance widths are
      // not: a controlled-impedance track must not be wider than computed either).
      if (job.widen_power)
        for (const auto& c : sc)
          for (const auto& cg : cat.categories)
            for (const auto& r : cg.rules)
              if (r.id == c.rule && r.kind == "width_for_current")
                for (const auto n : c.nets) widen_targets.push_back({n, c.cls.track_width, c.rule});
    }
    // --stitch-vias return: nets bound to a reference_plane rule want a via of the plane net near each of their
    // vias (doc 15 §4; the rule's stitch_via_mm, else the catalogue's general high-speed distance).
    if (stitch_return)
      for (const auto& in : det.instances) {
        if (in.confidence < cat.apply) continue;
        for (const auto& r : cat.categories[static_cast<std::size_t>(in.category)].rules) {
          if (r.kind != "reference_plane" || in.disabled(r.id)) continue;
          const std::string plane_name = r.params.contains("plane_net") && r.params["plane_net"].is_string() ? r.params["plane_net"].get<std::string>() : "GND";
          model::NetId plane = 0;
          if (const crules::Role* pr = in.role(crules::lower(plane_name)); pr && !pr->nets.empty()) plane = pr->nets.front();
          for (const auto& n : lb.board.nets)  // else the net of that name (last hierarchy component), lowest id
            if (plane == 0 && n.id > 0 && crules::upper(crules::net_leaf(n.name)) == crules::upper(plane_name)) plane = n.id;
          const std::string src = r.id + " " + lb.board.footprints[static_cast<std::size_t>(in.anchor)].reference;
          if (plane == 0) {
            log("  stitching: " + src + " names plane net " + plane_name + ", which this board does not have");
            continue;
          }
          const double mm = job.stitch_distance_mm > 0 ? job.stitch_distance_mm
                            : r.params.contains("stitch_via_mm") && r.params["stitch_via_mm"].is_number() ? r.params["stitch_via_mm"].get<double>()
                            : cat.stitch_via_within_mm;
          for (const auto& role : r.applies_to)
            if (const crules::Role* x = in.role(role))
              for (const auto n : x->nets) {
                const bool seen = std::any_of(stitch_returns.begin(), stitch_returns.end(), [&](const auto& y) { return y.signal == n && y.plane == plane; });
                if (n > 0 && n != plane && !seen) stitch_returns.push_back({n, plane, static_cast<Coord>(mm * 1e6), src});
              }
        }
      }
    // USB2-02 (P3): route each detected USB 2.0 D+/D- pair coupled first (a soft preference: the router falls back
    // to single tracks). Only pairs bound to exactly one net each.
    if (cr_mode == crules::Mode::Soft || cr_mode == crules::Mode::On)
      for (const auto& p : crules::usb_pairs(lb.board, cat, det)) {
        if (std::find(opt.pair_nets.begin(), opt.pair_nets.end(), p) != opt.pair_nets.end()) continue;
        opt.pair_nets.push_back(p);
        // The interface's own intra-pair skew limit (USB2-02 max_intra_skew_mm), unless the user gave one for all pairs.
        Coord skew = 0;
        for (const auto& c : cat.categories)
          for (const auto& r : c.rules)
            if (r.id == "USB2-02" && r.params.contains("max_intra_skew_mm") && r.params["max_intra_skew_mm"].is_number())
              skew = static_cast<Coord>(r.params["max_intra_skew_mm"].get<double>() * 1e6);
        opt.pair_net_skew.resize(opt.pair_nets.size(), 0);
        opt.pair_net_skew.back() = skew;
        log("  differential pair (USB2-02): " + lb.board.nets[static_cast<std::size_t>(p.first)].name + " / " +
            lb.board.nets[static_cast<std::size_t>(p.second)].name);
      }
    if (cr_mode == crules::Mode::On && !kos.empty()) {
      with_rules = lb.board;
      for (const auto& k : kos) {
        with_rules.zones.push_back(k.zone);
        log("  keep-out " + k.zone.name + " on " + [&] {
          std::string l;
          for (const auto& n : k.zone.layers) l += (l.empty() ? "" : "+") + n;
          return l;
        }());
      }
      route_board = &with_rules;
    }
    if (!job.out.empty()) {
      std::string side = job.out;
      if (side.ends_with(".kicad_pcb")) side.resize(side.size() - 10);
      side += ".tracemaker.kicad_dru";
      std::ofstream(side) << crules::dru_sidecar(lb.board, cat, det);
      log("component rules: generated custom rules written to " + side);
    }
  }
  // --power-width (D184): supply nets get the width unless a target is stated, and every net with a target is routed at it first.
  std::vector<Coord> wide_floor;  // by net: the class width a wide net is necked to at its pads
  if (job.power_width_mm > 0 || !net_current_map.empty()) {
    const Coord pw = static_cast<Coord>(std::llround(job.power_width_mm * 1e6));
    std::vector<Coord> best(lb.board.nets.size(), 0);
    for (const auto& t : widen_targets)
      if (static_cast<std::size_t>(t.net) < best.size()) best[static_cast<std::size_t>(t.net)] = std::max(best[static_cast<std::size_t>(t.net)], t.width);
    std::vector<std::uint8_t> paired(lb.board.nets.size(), 0);
    for (const auto& [a, b2] : opt.pair_nets) paired[static_cast<std::size_t>(a)] = paired[static_cast<std::size_t>(b2)] = 1;
    int supply = 0;
    if (pw > 0) {
      for (const auto& n : lb.board.nets)
        if (n.id > 0 && !paired[static_cast<std::size_t>(n.id)] && best[static_cast<std::size_t>(n.id)] == 0 && supply_net_name(n.name)) {
          widen_targets.push_back({n.id, pw, "power"});
          best[static_cast<std::size_t>(n.id)] = pw;
          ++supply;
        }
    }
    wide_floor.assign(lb.board.nets.size(), 0);
    std::string names;
    int wide = 0;
    for (const auto& n : lb.board.nets) {
      const auto i = static_cast<std::size_t>(n.id);
      if (n.id <= 0 || best[i] == 0 || paired[i]) continue;
      const Coord cw = std::max(rules.class_for(n.name).track_width, rules.minimums.track_width);
      if (best[i] <= cw) continue;
      opt.preferred_widths.push_back({n.name, best[i]});
      wide_floor[i] = cw;
      ++wide;
      if (names.size() < 200) names += (names.empty() ? "" : ", ") + n.name + fmt(" %.2f", nm_to_mm(best[i]));
    }
    log(fmt("power widths: %d supply nets at %.2f mm; %d nets routed wide first%s%s", supply, job.power_width_mm, wide, wide ? ": " : "", names.c_str()));
  }
  // Custom rules the router cannot apply (unreadable conditions, position-dependent disallow rules) are named
  // here, not only by `tracemaker drc`: the routed board may break them (rule 6).
  std::vector<std::string> engine_warnings;  // kept for the run report's list of what was not read
  {
    const drc::RuleEngine re(*route_board, rules);
    engine_warnings = re.warnings();
    for (const auto& w : engine_warnings) log("warning: " + w);
  }
  // Pre-route Pin & Gate Swapping (passes/pin_swap.hpp): untangle ratsnest crossings before planning/routing.
  passes::PinSwapResult pin_swap_res;
  nlohmann::json pin_swap_summary;
  if (!job.swap_pins.empty() || !job.swap_pins_file.empty() || job.auto_swap_passives) {
    passes::PinSwapOptions pso;
    pso.auto_passives = job.auto_swap_passives;
    for (const auto& s : job.swap_pins) pso.groups.push_back(passes::parse_swap_group_spec(s));
    if (!job.swap_pins_file.empty()) {
      auto fg = passes::parse_swap_groups_file(job.swap_pins_file);
      pso.groups.insert(pso.groups.end(), std::make_move_iterator(fg.begin()), std::make_move_iterator(fg.end()));
    }
    pin_swap_res = passes::optimize_pin_swaps(lb.board, pso);
    for (const auto& w : pin_swap_res.warnings) log("warning: " + w);
    if (route_board == &with_rules) {
      for (const auto& [pi, net] : pin_swap_res.pad_updates)
        if (pi >= 0 && static_cast<std::size_t>(pi) < with_rules.pads.size())
          with_rules.pads[static_cast<std::size_t>(pi)].net = net;
    }
    log(fmt("pin swap: %zu swap%s across %d group%s (crossings %ld -> %ld, wirelength %.2f -> %.2f mm)",
            pin_swap_res.swaps.size(), pin_swap_res.swaps.size() == 1 ? "" : "s",
            pin_swap_res.groups_considered, pin_swap_res.groups_considered == 1 ? "" : "s",
            pin_swap_res.crossings_before, pin_swap_res.crossings_after,
            pin_swap_res.wirelength_before_mm, pin_swap_res.wirelength_after_mm));
    pin_swap_summary = passes::pin_swaps_json(lb.board, pin_swap_res);
    if (!job.swap_report_out.empty()) {
      std::ofstream sf(job.swap_report_out);
      if (!sf) throw std::runtime_error("cannot write --swap-report file: " + job.swap_report_out);
      sf << pin_swap_summary.dump(2) << '\n';
    }
  }
  // Pre-route generated copper (--centerline-stubs, --replicate-channels): added to a mutable copy of
  // route_board so the router treats it as connected copper, and merged into res.tracks/res.vias afterwards.
  const model::Board* orig_route_board = route_board;
  model::Board with_pre;
  std::vector<model::Track> pre_tracks;
  std::vector<model::Via> pre_vias;
  if (job.centerline_stubs || job.replicate_channels) {
    with_pre = *route_board;
    if (job.centerline_stubs) {
      route::CenterlineStubOptions cso;
      cso.pitch = opt.pitch;
      cso.soft_zones = opt.soft_zones;
      const auto csr = route::plan_centerline_stubs(with_pre, rules, cso);
      for (const auto& t : csr.stubs) {
        with_pre.tracks.push_back(t);
        pre_tracks.push_back(t);
      }
      log(fmt("centerline stubs: %d placed (%d tight of %d SMD pads checked)", csr.stubs_placed, csr.tight_pads, csr.pads_checked));
    }
    if (job.replicate_channels) {
      passes::MultiChannelOptions mco;
      mco.soft_zones = opt.soft_zones;
      const auto groups = passes::detect_repeated_channels(with_pre, mco);
      if (!groups.empty()) {
        std::set<model::NetId> tmpl_nets;
        for (const auto& g : groups) tmpl_nets.insert(g.template_local_nets.begin(), g.template_local_nets.end());
        route::RouterOptions topt = opt;
        topt.sink = nullptr;
        topt.skip_nets.clear();
        for (std::size_t ni = 1; ni < with_pre.nets.size(); ++ni) {
          if (!tmpl_nets.count(static_cast<model::NetId>(ni))) topt.skip_nets.push_back(with_pre.nets[ni].name);
        }
        route::Router tr(with_pre, rules, topt);
        const auto tres = tr.run();
        std::vector<model::Track> rep_t;
        std::vector<model::Via> rep_v;
        const auto rres = passes::replicate_channel_copper(with_pre, rules, groups, tres.tracks, tres.vias, rep_t, rep_v, opt.soft_zones);
        for (const auto& t : tres.tracks) with_pre.tracks.push_back(t), pre_tracks.push_back(t);
        for (const auto& v : tres.vias) with_pre.vias.push_back(v), pre_vias.push_back(v);
        for (const auto& t : rep_t) with_pre.tracks.push_back(t), pre_tracks.push_back(t);
        for (const auto& v : rep_v) with_pre.vias.push_back(v), pre_vias.push_back(v);
        log(fmt("multi-channel replication: %d group%s, %d replica%s; %d nets replicated (%d tracks, %d vias), %d skipped by DRC",
                rres.groups_found, rres.groups_found == 1 ? "" : "s", rres.replicas_found, rres.replicas_found == 1 ? "" : "s",
                rres.nets_replicated, rres.tracks_added, rres.vias_added, rres.nets_skipped_drc));
      } else {
        log("multi-channel replication: no repeated isomorphic sub-circuits detected");
      }
    }
    if (!pre_tracks.empty() || !pre_vias.empty()) route_board = &with_pre;
  }
  // Buses (doc 05 §38): the groups asked for, with the nets found for each, so a wrong pattern shows before routing.
  std::vector<route::BusGroup> bus_groups;
  if (!job.buses.empty() || job.detect_buses) {
    std::vector<std::string> notes;
    bus_groups = resolve_buses(*route_board, rules, job.buses, job.detect_buses, job.bus_skew_mm, &notes);
    for (const auto& n : notes) log(n);
    log(fmt("buses: %zu group%s", bus_groups.size(), bus_groups.size() == 1 ? "" : "s"));
    for (const auto& g : bus_groups) {
      std::string nets;
      for (const auto n : g.members) nets += (nets.empty() ? "" : " ") + lb.board.nets[static_cast<std::size_t>(n)].name;
      log(fmt("  bus %s (%s, %zu nets, %s): %s", g.name.c_str(), g.source.c_str(), g.members.size(),
              g.skew_limit > 0 ? fmt("skew limit %.3f mm from the %s", nm_to_mm(g.skew_limit), g.skew_source.c_str()).c_str() : "no skew limit", nets.c_str()));
      opt.buses.push_back({g.name, g.members, g.skew_limit});
    }
  }
  // xSignals (cross-passive pin-to-pin signal paths, route/xsignal.hpp).
  std::vector<route::XSignal> detected_xsignals;
  if (job.xsignals || !job.xsignal_groups.empty()) {
    const Coord xs_skew_nm = job.xsignal_skew_mm > 0 ? mm_to_nm(job.xsignal_skew_mm) : (job.bus_skew_mm > 0 ? mm_to_nm(job.bus_skew_mm) : Coord{0});
    for (const auto& spec : job.xsignal_groups) {
      auto xg = route::xsignal_group_from_option(*route_board, spec, xs_skew_nm);
      log(fmt("xsignal group %s (%zu members, skew limit %.3f mm)", xg.name.c_str(), xg.members.size(), nm_to_mm(xg.skew_limit)));
      opt.xsignal_groups.push_back(std::move(xg));
    }
    if (job.xsignals) {
      job.return_paths.follow_xsignals = true;
      detected_xsignals = route::detect_xsignals(*route_board);
      log(fmt("xsignals: %zu cross-passive signal path%s detected", detected_xsignals.size(), detected_xsignals.size() == 1 ? "" : "s"));
      for (const auto& bg : bus_groups) {
        const Coord lim = bg.skew_limit > 0 ? bg.skew_limit : xs_skew_nm;
        auto xg = route::xsignal_group_from_nets(*route_board, bg.name, bg.members, lim);
        if (xg.members.size() >= 2) {
          log(fmt("  xsignal bus %s: %zu stitched paths (skew limit %.3f mm)", xg.name.c_str(), xg.members.size(), nm_to_mm(xg.skew_limit)));
          opt.xsignal_groups.push_back(std::move(xg));
        }
      }
    }
  }
  // Corridor Route Guides (route/route_guide.hpp).
  if (job.route_guides || !job.route_guide_specs.empty()) {
    if (job.route_guides) {
      std::vector<std::string> rg_notes;
      auto bg = route::parse_board_route_guides(*route_board, rules, bus_groups, &rg_notes);
      for (const auto& n : rg_notes) log("warning: " + n);
      opt.route_guides.insert(opt.route_guides.end(), std::make_move_iterator(bg.begin()), std::make_move_iterator(bg.end()));
    }
    for (const auto& spec : job.route_guide_specs) {
      opt.route_guides.push_back(route::parse_route_guide_spec(*route_board, rules, bus_groups, spec));
    }
    if (!opt.route_guides.empty()) {
      log(fmt("route guides: %zu corridor%s loaded", opt.route_guides.size(), opt.route_guides.size() == 1 ? "" : "s"));
      for (const auto& rg : opt.route_guides)
        log(fmt("  guide %s (%s, %zu nets, %s, radius %.2f mm)", rg.name.c_str(), rg.source.c_str(), rg.nets.size(),
                rg.hard ? "hard" : "soft", nm_to_mm(rg.radius)));
    }
  }
  // KiCad 10 tuning profiles (doc 05 §58, D145). The router has one width per net. A single-ended profile's nets are routed at the widest
  // of the profile's widths (so their clearance holds at any of them) and narrowed afterwards, layer by layer, to the profile's width there:
  // narrower copper cannot break a clearance. A pair's gap would change with the width, so a differential profile's pairs are routed at the
  // width and gap of one layer and kept off the layers with another width or gap: a layer the class's SMD pads are on, then the geometry
  // most of the profile's layers share, then the first.
  nlohmann::json tuning_summary;
  std::map<model::NetId, std::vector<Coord>> tuning_widths;  // net -> profile width per copper index (0 = none)
  for (auto& c : rules.classes) {
    const model::TuningProfile* p = rules.profile_of(c);
    if (!p) continue;
    std::vector<const model::TuningLayer*> on;  // the profile's layers that the board has, with a width
    for (const auto& l : p->layers)
      if (l.width > 0 && lb.board.copper_index(l.layer) >= 0) on.push_back(&l);
    if (on.empty()) continue;
    const model::TuningLayer* from = on[0];
    nlohmann::json excluded = nlohmann::json::array();
    if (p->differential) {
      auto same = [](const model::TuningLayer* x, const model::TuningLayer* y) { return x->width == y->width && x->gap == y->gap; };
      auto uses = [&](const model::TuningLayer* x) { return std::count_if(on.begin(), on.end(), [&](const auto* y) { return same(x, y); }); };
      // Prefer the layers the class's SMD pads are on: a pair kept off its own pads' layer could not leave them.
      std::vector<bool> pad_layer(static_cast<std::size_t>(lb.board.copper_count()), false);
      for (const auto& pad : lb.board.pads)
        if (pad.net > 0 && std::popcount(pad.copper) == 1 && rules.class_for(lb.board.nets[static_cast<std::size_t>(pad.net)].name).name == c.name)
          pad_layer[static_cast<std::size_t>(std::countr_zero(pad.copper))] = true;
      auto on_pads = [&](const model::TuningLayer* x) { return pad_layer[static_cast<std::size_t>(lb.board.copper_index(x->layer))]; };
      for (const auto* l : on)
        if (std::pair(on_pads(l), uses(l)) > std::pair(on_pads(from), uses(from))) from = l;
      c.diff_pair_width = c.track_width = from->width;  // uncoupled pieces of a pair have the profile's width too
      c.tuning_pair_gap = from->gap;
      for (const auto* l : on) {
        if (same(l, from)) continue;
        model::CustomRule no_track{"tuning profile '" + p->name + "' on " + l->layer, "A.hasExactNetclass('" + c.name + "') && A.inDiffPair('*')", l->layer, "error", {}};
        no_track.constraints.push_back({"disallow", std::nullopt, std::nullopt, std::nullopt, {"track"}});
        opt.extra_rules.push_back(no_track);
        excluded.push_back({{"layer", l->layer}, {"width_mm", nm_to_mm(l->width)}, {"gap_mm", nm_to_mm(l->gap)}});
      }
    } else {
      for (const auto* l : on)
        if (l->width > from->width) from = l;
      // KiCad's width rule holds every track of the class, a pair's halves too.
      c.diff_pair_width = c.track_width = from->width;
      std::vector<Coord> widths(static_cast<std::size_t>(lb.board.copper_count()), 0);
      for (const auto* l : on) widths[static_cast<std::size_t>(lb.board.copper_index(l->layer))] = std::max(l->width, rules.minimums.track_width);
      for (std::size_t n = 1; n < lb.board.nets.size(); ++n)
        if (rules.class_for(lb.board.nets[n].name).name == c.name) tuning_widths[static_cast<model::NetId>(n)] = widths;
    }
    // The profile's width is also KiCad's minimum there: no neck-down for the class's nets.
    for (std::size_t n = 1; n < lb.board.nets.size(); ++n)
      if (rules.class_for(lb.board.nets[n].name).name == c.name) opt.no_neck_nets.push_back(lb.board.nets[n].name);
    nlohmann::json layers = nlohmann::json::array();
    for (const auto* l : on) layers.push_back({{"layer", l->layer}, {"width_mm", nm_to_mm(l->width)}, {"gap_mm", nm_to_mm(l->gap)}});
    log(fmt("tuning profile %s (net class %s, %s): routed at %.3f mm (the width on %s)%s", p->name.c_str(), c.name.c_str(),
            p->differential ? "differential pairs" : "single-ended", nm_to_mm(from->width), from->layer.c_str(),
            p->differential ? (excluded.empty() ? "" : fmt("; pairs kept off %zu layer%s with another width or gap", excluded.size(), excluded.size() == 1 ? "" : "s").c_str())
                            : "; narrowed to each layer's width after routing"));
    if (tuning_summary.is_null()) tuning_summary = nlohmann::json::array();
    tuning_summary.push_back({{"net_class", c.name}, {"profile", p->name}, {"differential", p->differential}, {"route_width_mm", nm_to_mm(from->width)},
                              {"route_width_from", from->layer}, {"pair_gap_mm", p->differential ? nm_to_mm(from->gap) : 0.0}, {"layers", layers},
                              {"layers_without_tracks", excluded}});
  }
  for (const auto& c : rules.classes)
    if (!c.tuning_profile.empty() && !rules.profile_of(c))
      log("warning: net class " + c.name + " names tuning profile " + c.tuning_profile + ", which the project does not define (KiCad: missing_tuning_profile)");
  // Critical nets (issue #24, doc 05 §44): the names the user gave and, with --critical-auto, the nets the component rules' roles make critical.
  std::vector<crules::CriticalNet> critical;
  bool critical_audit_only = false;
  {
    const bool si = job.si_rules;
    const bool want_auto = job.critical_auto || si;
    const bool want_first = job.critical_first || si;
    const double via_mult = job.critical_via_given || !si ? job.critical_via_mult : 3.0;
    const double split = job.split_cost_given || !si ? job.split_cost : 4.0;
    // Audit only: no critical option given, a plane to audit against. The nets are found as --critical-auto finds them and handed to nothing but the
    // audit after the route, so the copper is the run's without it.
    bool plane = false;
    for (const auto& z : lb.board.zones) plane = plane || (!z.rule_area && z.net > 0);
    plane = plane && lb.board.copper_count() > 1;
    const bool audit_only = job.critical_audit && plane && job.critical_nets.empty() && !want_auto && !want_first && !job.critical_via_given &&
                            !job.split_cost_given && !job.split_hard && job.critical_via_max == 0;
    critical_audit_only = audit_only;
    if (!job.critical_nets.empty() || want_auto || audit_only) {
      std::map<model::NetId, crules::CriticalNet> found;
      for (const auto& n : lb.board.nets) {
        if (n.id <= 0 || n.name.empty()) continue;
        for (const auto& pat : job.critical_nets)
          if (model::wildcard_match(pat, n.name)) {
            found[n.id] = {n.id, 1, "named (--critical-nets " + pat + ")"};
            break;
          }
      }
      if (want_auto || audit_only) {
        const auto& cat = crules::builtin_catalogue();
        crules::Overrides ov;  // the user's override file (doc 15 §6.3) changes what a part is, and so which nets are critical
        if (!job.rules_override.empty()) ov = crules::load_overrides_file(job.rules_override, cat);
        const auto det = crules::detect(lb.board, cat, job.rules_override.empty() ? nullptr : &ov);
        auto pairs = opt.pair_nets;
        for (const auto& p : route::named_pairs(lb.board, drc::RuleEngine(lb.board, rules)))
          if (std::find(pairs.begin(), pairs.end(), p) == pairs.end()) pairs.push_back(p);
        for (const auto& c : crules::critical_nets(lb.board, cat, det, pairs))
          if (!found.count(c.net)) found[c.net] = c;
      }
      for (const auto& [id, c] : found) critical.push_back(c);
      std::stable_sort(critical.begin(), critical.end(), [](const crules::CriticalNet& a, const crules::CriticalNet& c) { return a.tier < c.tier; });
    }
    if (audit_only) {
      if (!critical.empty())
        log(fmt("critical nets: %zu found (component roles and differential pairs), audited after the route only; --critical-auto and the options of "
                "doc 05 §44 route them with care, --no-critical-audit skips the audit", critical.size()));
    } else {
    for (const auto& c : critical) opt.critical.emplace_back(lb.board.nets[static_cast<std::size_t>(c.net)].name, c.tier);
    opt.critical_first = want_first && !critical.empty();
    opt.critical_via_mult = via_mult;
    opt.split_cost = critical.empty() ? 0.0 : split;
    opt.split_hard = job.split_hard && !critical.empty();
    if ((opt.split_cost > 0 || opt.split_hard) && !critical.empty()) {  // zones without fills are refilled once here, not by every variant
      bool unfilled = false;
      for (const auto& z : route_board->zones) unfilled = unfilled || (!z.rule_area && z.net > 0 && z.fills.empty());
      if (unfilled) opt.reference_fills = std::make_shared<const model::Board>(drc::refill_zones(*route_board, rules).board);
    }
    if (!critical.empty() || job.critical_auto || si || !job.critical_nets.empty()) {
      std::string lines;
      for (int tier = 1; tier <= 3; ++tier) {
        std::string names;
        int n = 0;
        for (const auto& c : critical)
          if (c.tier == tier && ++n <= 8) names += (names.empty() ? "" : ", ") + lb.board.nets[static_cast<std::size_t>(c.net)].name;
        const int total = static_cast<int>(std::count_if(critical.begin(), critical.end(), [&](const crules::CriticalNet& c) { return c.tier == tier; }));
        if (total > 0) lines += fmt("%s tier %d: %d (%s%s)", lines.empty() ? "" : "; ", tier, total, names.c_str(), total > 8 ? ", ..." : "");
      }
      log(fmt("critical nets: %zu%s%s", critical.size(), lines.empty() ? "" : " - ", lines.c_str()));
      log(fmt("  routed first: %s; via cost x%.3g; over a plane void: %s", opt.critical_first ? "yes" : "no", opt.critical_via_mult,
              opt.split_hard ? "not allowed" : opt.split_cost > 0 ? fmt("+%.3g pitches per lattice step", opt.split_cost).c_str() : "free"));
    }
    }
  }
  if (!job.warm_pcb.empty()) {  // copper of an earlier solution (looser rules, legalised): the router keeps what is legal
    const auto wb = io::read_board_file(job.warm_pcb);
    for (const auto& t : wb.board.tracks)
      if (!t.locked) opt.warm_tracks.push_back(t);
    for (const auto& v : wb.board.vias) opt.warm_vias.push_back(v);
    opt.state_recheck = true;
    log(fmt("warm start from %s: %zu tracks, %zu vias", job.warm_pcb.c_str(), opt.warm_tracks.size(), opt.warm_vias.size()));
  }
  // --only-net / --skip-net patterns (staged routing, issue #56): resolved here into the names the router skips.
  if (!job.only_nets.empty() || !job.skip_nets.empty()) {
    auto matches = [](const std::vector<std::string>& pats, const std::string& net_name) {
      return std::any_of(pats.begin(), pats.end(), [&](const std::string& p) { return p == net_name || model::pattern_match(p, net_name); });
    };
    for (const auto* pats : {&job.only_nets, &job.skip_nets})
      for (const auto& p : *pats)
        if (std::none_of(lb.board.nets.begin(), lb.board.nets.end(), [&](const model::Net& n) { return n.id > 0 && (p == n.name || model::pattern_match(p, n.name)); }))
          log("warning: net pattern '" + p + "' matches no net of the board");
    int skipped = 0;
    for (const auto& n : lb.board.nets) {
      if (n.id <= 0 || n.name.empty()) continue;
      const bool skip = (!job.only_nets.empty() && !matches(job.only_nets, n.name)) || matches(job.skip_nets, n.name);
      if (skip && std::find(opt.skip_nets.begin(), opt.skip_nets.end(), n.name) == opt.skip_nets.end()) opt.skip_nets.push_back(n.name), ++skipped;
    }
    log(fmt("nets: %d of %zu left unrouted by --only-net / --skip-net", skipped, lb.board.nets.size() > 0 ? lb.board.nets.size() - 1 : 0));
  }
  bool input_copper = false;  // the board came with unlocked tracks or vias (--repair auto)
  for (const auto& t : lb.board.tracks) input_copper = input_copper || !t.locked;
  for (const auto& v : lb.board.vias) input_copper = input_copper || !v.locked;
  auto& res = out.result;
  // The after-route stages below may not undo the router's tuning (D173, issue #60): a stage's copper is kept only if no net is
  // further outside a `length` or `skew` rule with it than without it, measured as the DRC measures the written board.
  const bool length_rules = std::any_of(rules.custom.begin(), rules.custom.end(), [](const model::CustomRule& c) {
    return std::any_of(c.constraints.begin(), c.constraints.end(), [](const model::Constraint& k) { return k.type == "length" || k.type == "skew"; });
  });
  auto length_faults_of = [&](const std::vector<model::Track>& tracks, const std::vector<model::Via>& vias) {
    model::Board bd = *route_board;
    bd.tracks.insert(bd.tracks.end(), tracks.begin(), tracks.end());
    bd.vias.insert(bd.vias.end(), vias.begin(), vias.end());
    return drc::length_faults(bd, rules);
  };
  auto lengths_no_worse = [&](const std::vector<model::Track>& t0, const std::vector<model::Via>& v0, const std::vector<model::Track>& t1,
                              const std::vector<model::Via>& v1) {
    return !length_rules || drc::length_faults_no_worse(length_faults_of(t0, v0), length_faults_of(t1, v1));
  };
  auto route_t0 = std::chrono::steady_clock::now();  // --time covers one routing run, the refill repair after it included
  std::vector<int> ran;
  int best_index = 0;
  std::string best_name;
  nlohmann::json variant_rows = nlohmann::json::array();
  // The variant set is a setting, never derived from the thread count when a work budget makes the run
  // deterministic: then `--threads` only changes how fast the same variants finish (requirement N3, D47).
  const int threads = std::max(1, job.threads);
  // An explicit --variants may go beyond the eight designed variants: the extras are seeded diversifications
  // (doc 16: on hard dense breakouts the winning variant is spread over the portfolio, so more seeds find more).
  const int variants = std::clamp(job.variants > 0 ? job.variants : opt.work_budget > 0 ? route::portfolio_size() : threads, 1,
                                  job.variants > 0 ? 64 : route::portfolio_size());
  route::WorkProfile all_work;  // summed over the portfolio's variants (and over the advised runs)

  // Advice (doc 17): a file given with --advice is applied from the first run on. Its hints go to advised variants next to the
  // unadvised ones, so the result can only be better than without it.
  nlohmann::json advice_summary;  // null without advice
  auto announce_advice = [&](const advice::Applied& ap, const char* origin) {
    log(fmt("advice (%s): %s%s", origin, ap.set.source.c_str(), ap.report["note"].get<std::string>().empty() ? "" : (" - " + ap.report["note"].get<std::string>()).c_str()));
    for (const auto& h : ap.report["hints"]) {
      log("  " + h["text"].get<std::string>());
      if (opt.sink) opt.sink->publish(nlohmann::json{{"type", "advice.hint"}, {"kind", h["kind"]}, {"text", h["text"]}, {"origin", origin}}.dump());
    }
    for (const auto& w : ap.warnings) log("  warning: " + w);
  };
  if (!job.advice.empty()) {
    const auto adv = advice::load_advice_file(job.advice);  // refused with the file and the entry on any problem
    auto ap = advice::apply_advice(adv, lb.board);
    if (job.advice_variants > 0) ap.set.variants = std::clamp(job.advice_variants, 1, advice::kMaxVariants);
    announce_advice(ap, "file");
    opt.advice = ap.set;
    advice_summary = {{"file", ap.report}, {"warnings", ap.warnings}};
  }
  // Variants the knowledge base knows are the unadvised ones; advised copies are not recorded there.
  auto unadvised_only = [](std::vector<int> v) {
    v.erase(std::remove_if(v.begin(), v.end(), [](int i) { return i >= route::kAdvisedIndex; }), v.end());
    return v;
  };
  // One routing run under the options `o`: the portfolio when several variants run or advice adds some, else one router.
  struct Run {
    route::RouteResult res;
    std::vector<int> ran;
    int best_index = 0;
    std::string best_name;
    nlohmann::json rows = nlohmann::json::array();
    route::WorkProfile work;
    std::vector<std::pair<Coord, int>> ramp_stages;  // relaxed stages of the run: clearance lowered by, best count routed
    int unadvised_best = -1, advised_best = -1;  // routed counts of the best variant of each kind (-1: none ran)
  };
  std::string live_stage;  // what the live page's stage line says a routing run is part of ("rescue: ")
  // --pour-after: the routing runs' copy of the board without fills on those layers (zone indices kept).
  std::unique_ptr<model::Board> pour_after_board;
  if (!job.pour_after.empty()) {
    model::LayerMask mask = 0;
    std::string names;
    for (std::size_t at = 0; at <= job.pour_after.size();) {
      const std::size_t comma = std::min(job.pour_after.find(',', at), job.pour_after.size());
      const std::string layer = job.pour_after.substr(at, comma - at);
      at = comma + 1;
      if (layer.empty()) continue;
      const int l = route_board->copper_index(layer);
      if (l < 0) throw std::invalid_argument("--pour-after: no copper layer '" + layer + "'");
      mask |= model::layer_bit(l);
      names += (names.empty() ? "" : ", ") + layer;
    }
    pour_after_board = std::make_unique<model::Board>(*route_board);
    int cleared = 0;
    for (auto& z : pour_after_board->zones) {
      if (z.rule_area || z.net <= 0 || !(z.copper & mask)) continue;
      const auto before = z.fills.size();
      z.fills.erase(std::remove_if(z.fills.begin(), z.fills.end(), [&](const auto& f) { return (model::layer_bit(f.first) & mask) != 0; }),
                    z.fills.end());
      cleared += static_cast<int>(before - z.fills.size());
    }
    log(fmt("pour after: routing sees no fill on %s (%d fill pieces): pads there reach a plane on another layer by a via", names.c_str(), cleared));
  }
  const model::Board& routing_board = pour_after_board ? *pour_after_board : *route_board;
  auto run_once = [&](const route::RouterOptions& o, int round, bool use_kb) {
    Run r;
    // The round-based options (--relax, --rounds, --round-work, --ramp-from) are implemented in the portfolio; given with one
    // variant they were silently ignored, so they run a portfolio of one (M17: the C1 experiment found it).
    const bool rounds_asked = o.relax || o.rounds > 1 || o.round_work > 0 || o.ramp_from_mm > 0;
    if (variants > 1 || o.advice.active() || rounds_asked) {
      // --relax budgets by rounds, not by --work (soak 2026-10-25: a --work run took the full --time); say so instead of surprising.
      if (round <= 0 && o.relax && o.work_budget > 0 && o.round_work <= 0)
        log("relax: rounds of 20 M work until the board is complete; --work does not limit them (bound with --round-work, --rounds or --time)");
      std::vector<int> pick;
      if (use_kb && kb && variants < route::portfolio_size()) pick = kb->choose_variants(feat, route::portfolio_size(), variants, o.seed);
      if (const char* e = std::getenv("TM_PICK_VARIANTS")) {  // debugging: run these variant indices of the list only (comma separated)
        pick.clear();
        for (const char* q = e; *q;) {
          char* end = nullptr;
          pick.push_back(static_cast<int>(std::strtol(q, &end, 10)));
          q = *end ? end + 1 : end;
        }
      }
      live::field("stage", live_stage + fmt("%s: %d variants", o.relax ? "relax, route, legalise" : "routing", variants));
      log(fmt("portfolio: %d variants%s on %d thread%s", variants, o.advice.active() ? fmt(" + %d advised", std::min(o.advice.variants, variants)).c_str() : "",
              std::min(threads, variants), std::min(threads, variants) == 1 ? "" : "s"));
      auto pr = route::route_portfolio(routing_board, rules, o, variants, pick, threads);
      for (std::size_t i = 0; i < pr.variants.size(); ++i) {
        log(fmt("  variant %d %-30s routed %d in %.1f s%s", pr.indices[i], pr.variants[i].c_str(), pr.routed[i], pr.seconds[i],
                static_cast<int>(i) == pr.best_variant ? "  <- best" : ""));
        nlohmann::json row{{"variant", pr.indices[i]}, {"name", pr.variants[i]}, {"routed", pr.routed[i]}, {"seconds", pr.seconds[i]},
                           {"best", static_cast<int>(i) == pr.best_variant}};
        if (round > 0) row["round"] = round;
        r.rows.push_back(std::move(row));
        int& best = pr.indices[i] >= route::kAdvisedIndex ? r.advised_best : r.unadvised_best;
        best = std::max(best, pr.routed[i]);
      }
      r.ran = pr.indices;
      r.best_index = pr.indices[static_cast<std::size_t>(pr.best_variant)];
      r.best_name = pr.variants[static_cast<std::size_t>(pr.best_variant)];
      r.res = std::move(pr.best);
      r.ramp_stages = pr.ramp_stages;
      for (const auto& w : pr.work)
        for (int p = 0; p < route::kWorkPhases; ++p) r.work.phase[static_cast<std::size_t>(p)] += w.phase[static_cast<std::size_t>(p)];
    } else {
      live::field("stage", live_stage + "routing: one router");
      r.res = route::Router(routing_board, rules, o).run();
      r.ran = {0};
      r.work = r.res.work;
    }
    return r;
  };
  {
    Run first = run_once(opt, 0, true);
    res = std::move(first.res);
    ran = std::move(first.ran);
    best_index = first.best_index;
    best_name = std::move(first.best_name);
    variant_rows = std::move(first.rows);
    all_work = first.work;
    if (!advice_summary.is_null()) {
      advice_summary["unadvised_best_routed"] = first.unadvised_best;
      advice_summary["advised_best_routed"] = first.advised_best;
      advice_summary["winner_advised"] = best_index >= route::kAdvisedIndex;
      log(fmt("advice: best unadvised variant routed %d, best advised %d%s", first.unadvised_best, first.advised_best,
              best_index >= route::kAdvisedIndex ? " (an advised variant won)" : ""));
    }
  }
  // The relax rescue (doc 05 §68, D160; §71, D163): a board the plain run leaves with open connections is routed again with relax,
  // route, legalise (§41.3) on a budget of its own per pass: --time again and, with --work, rounds of at most 20 M work that add up to
  // --work. By default two passes: relax started from the plain run's routes (warm), then, if connections are still open, from
  // nothing (fresh). A pass's result is kept only if it is better than the best so far, so no board ends worse than the plain run; a
  // complete board never gets here.
  const std::vector<int> plain_ran = ran;  // the knowledge base learns which plain variants win, not the rescue's
  bool best_from_rescue = false;
  nlohmann::json rescue_summary;
  if (job.rescue && !opt.relax && res.routed < res.connections) {
    const int routed_before = res.routed;
    const std::vector<route::ConnRoute> plain_routes = res.conn_routes;
    std::vector<bool> passes;  // true: warm
    if (job.rescue_mode != "fresh") passes.push_back(true);
    if (job.rescue_mode != "warm") passes.push_back(false);
    nlohmann::json pass_rows = nlohmann::json::array();
    double rescue_s = 0;
    int last_routed = res.routed;
    for (std::size_t pi = 0; pi < passes.size(); ++pi) {
      const bool warm = passes[pi];
      if (res.routed >= res.connections) break;
      route::RouterOptions o2 = opt;
      if (job.time_total_s > 0) {  // the passes left share what is left of the job's time (D186)
        const double left = total_left();
        if (left < kMinStage) {
          log(fmt("rescue: skipped, --time-total (%.0f s) is used up", job.time_total_s));
          break;
        }
        o2.time_limit_s = left / static_cast<double>(passes.size() - pi);
      }
      o2.relax = true;
      o2.relax_late = false;
      o2.sink = nullptr;
      o2.rounds = 0, o2.round_work = 0;  // relax's own: rounds of 20 M until complete or --time
      if (warm) o2.start_routes = &plain_routes;
      o2.warm_floor = false;  // the pass's result is kept only if it beats the plain one anyway
      if (opt.work_budget > 0) {
        constexpr long kRescueRound = 20'000'000;
        const long rounds = std::max(1L, (opt.work_budget + kRescueRound - 1) / kRescueRound);
        o2.rounds = static_cast<int>(rounds);
        o2.round_work = std::max(1L, opt.work_budget / rounds);
      }
      const char* mode = warm ? "warm" : "fresh";
      if (opt.sink) opt.sink->publish(server::stage("rescue", "begin", fmt("%s: %d connections open", mode, res.connections - res.routed)));
      log(fmt("rescue (%s): %d of %d connections are open; routing again with relax (%s%s)", mode, res.connections - res.routed, res.connections,
              warm ? "from the plain routes, " : "from nothing, ",
              opt.work_budget > 0 ? fmt("%d round%s of %ld work", o2.rounds, o2.rounds == 1 ? "" : "s", o2.round_work).c_str() : fmt("up to %.0f s", o2.time_limit_s).c_str()));
      route_t0 = std::chrono::steady_clock::now();
      if (warm || passes.size() == 1) live::field("first pass", fmt("%d of %d routed", routed_before, res.connections));
      live_stage = fmt("rescue (%s): ", mode);
      Run next = run_once(o2, 0, false);
      const double pass_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - route_t0).count();  // a relax result's own clock is its last round's
      rescue_s += pass_s;
      for (int p = 0; p < route::kWorkPhases; ++p) all_work.phase[static_cast<std::size_t>(p)] += next.work.phase[static_cast<std::size_t>(p)];
      const bool better = route::route_result_better(next.res, res);
      log(fmt("rescue (%s): %d -> %d routed%s", mode, res.routed, next.res.routed, better ? " (the relax result is kept)" : " (no gain: the result before stands)"));
      nlohmann::json stages = nlohmann::json::array();  // relaxed under lowered clearances first, then legalised (doc 05 §41.3)
      for (const auto& [lowered, n] : next.ramp_stages) stages.push_back({{"clearance_lowered_mm", std::round(nm_to_mm(lowered) * 10000) / 10000}, {"routed", n}});
      pass_rows.push_back({{"mode", mode}, {"routed", next.res.routed}, {"adopted", better}, {"seconds", pass_s}, {"relaxed_stages", stages}});
      last_routed = next.res.routed;
      for (auto& row : next.rows) {
        row["stage"] = "rescue";
        row["rescue_mode"] = mode;
        row["rescue_kept"] = better;
        variant_rows.push_back(std::move(row));
      }
      if (better) {
        best_from_rescue = true;
        res = std::move(next.res);
        ran = std::move(next.ran);
        best_index = next.best_index;
        best_name = std::string("rescue (") + mode + "): " + next.best_name;
      }
      if (opt.sink) opt.sink->publish(server::stage("rescue", "end", fmt("%s: %d routed%s", mode, res.routed, better ? ", kept" : ", not kept")));
    }
    // routed_after: the last pass's own count (kept or not), as D160 reported it; `routed` of the summary is what stands.
    rescue_summary = {{"routed_before", routed_before}, {"routed_after", last_routed}, {"connections", res.connections}, {"adopted", best_from_rescue},
                      {"seconds", rescue_s}, {"mode", job.rescue_mode}, {"passes", pass_rows}};
  }
  // The advisor (doc 17 §5): consulted only when connections are left. It gets the stuck report, answers with an advice file,
  // and the board is routed again with it; the better result of the two stands. A missing, slow or nonsensical advisor is a
  // warning and the run goes on as it was (rule 5).
  nlohmann::json advisor_rounds = nlohmann::json::array();
  if (!job.advisor.empty() || !job.stuck_report_out.empty()) {
    const int total_rounds = job.advisor.empty() ? 1 : std::max(job.advisor_rounds, 1);
    live::field("stage", "advisor");
    std::string advice_base = job.advice_out;
    if (advice_base.empty() && !job.out.empty()) {
      advice_base = job.out;
      if (advice_base.ends_with(".kicad_pcb")) advice_base.resize(advice_base.size() - 10);
      advice_base += ".advice.json";
    }
    nlohmann::json previous = advice_summary.is_null() ? nlohmann::json() : advice_summary["file"];
    for (int round = 1; round <= total_rounds; ++round) {
      nlohmann::json rj{{"round", round}, {"routed_before", res.routed}, {"connections", res.connections}};
      advice::StuckInput si;
      si.board = &lb.board;
      si.rules = &rules;
      si.result = &res;
      si.board_name = name;
      si.seconds = res.seconds;
      si.variants = variant_rows;
      si.previous_advice = previous;
      si.redact = job.advisor_redact;
      si.soft_zones = opt.soft_zones;
      si.vias_off_pads_below_mm = opt.vias_off_pads ? opt.vias_off_pads_below_mm : 0.0;
      const auto report = advice::build_stuck_report(si);
      if (!job.stuck_report_out.empty() && round == 1) {
        std::ofstream(job.stuck_report_out) << report.json.dump(1);
        log("stuck report written to " + job.stuck_report_out);
      }
      if (job.advisor.empty()) break;
      if (res.routed >= res.connections) {
        log("advisor: every connection is routed, it is not consulted");
        rj["skipped"] = "complete";
        advisor_rounds.push_back(rj);
        break;
      }
      if (opt.sink) opt.sink->publish(server::stage("advisor", "begin", fmt("%d connections open", res.connections - res.routed)));
      log(fmt("advisor: %d of %d connections are open; consulting it (limit %.0f s%s)", res.connections - res.routed, res.connections, job.advisor_timeout_s,
              job.advisor_redact ? ", names redacted" : ""));
      const auto c = advice::consult_advisor({job.advisor, job.advisor_timeout_s}, report.json, report.aliases, "the advisor's answer");
      rj["advisor"] = c.summary;
      auto stop = [&](const std::string& why) {
        log("warning: " + why + "; the run goes on without it");
        rj["error"] = why;
        advisor_rounds.push_back(rj);
        if (opt.sink) {
          opt.sink->publish(nlohmann::json{{"type", "advice.rejected"}, {"why", why}}.dump());
          opt.sink->publish(server::stage("advisor", "end", why));
        }
      };
      if (!c.ok) {
        stop(c.error);
        break;
      }
      advice::Applied ap;
      try {
        ap = advice::apply_advice(c.advice, lb.board);
      } catch (const std::exception& e) {
        stop(std::string("the advisor's advice was refused: ") + e.what());
        break;
      }
      ap.set.source = "the advisor";
      if (job.advice_variants > 0) ap.set.variants = std::clamp(job.advice_variants, 1, advice::kMaxVariants);
      // Saved with the real names (aliases undone), so `--advice FILE` repeats this run.
      std::string saved;
      if (!advice_base.empty()) {
        saved = total_rounds > 1 ? advice_base.substr(0, advice_base.size() - 5) + "." + std::to_string(round) + ".json" : advice_base;
        std::ofstream(saved) << advice::advice_to_json(c.advice).dump(2) << "\n";
        if (total_rounds > 1) std::ofstream(advice_base) << advice::advice_to_json(c.advice).dump(2) << "\n";
        rj["advice_file"] = saved;
        ap.set.source = saved;
        log("advice saved to " + saved);
      }
      announce_advice(ap, "advisor");
      rj["hints"] = ap.report["hints"];
      route::RouterOptions o2 = opt;
      o2.advice = ap.set;
      o2.sink = nullptr;
      if (job.time_total_s > 0) {
        if (total_left() < kMinStage) {
          stop(fmt("--time-total (%.0f s) is used up", job.time_total_s));
          break;
        }
        o2.time_limit_s = cap(o2.time_limit_s);
      }
      route_t0 = std::chrono::steady_clock::now();
      live_stage = fmt("advisor round %d: ", round);
      Run next = run_once(o2, round, false);
      for (int p = 0; p < route::kWorkPhases; ++p) all_work.phase[static_cast<std::size_t>(p)] += next.work.phase[static_cast<std::size_t>(p)];
      const bool adopt = route::route_result_better(next.res, res);
      rj["routed_after"] = next.res.routed;
      rj["unadvised_best_routed"] = next.unadvised_best;
      rj["advised_best_routed"] = next.advised_best;
      rj["adopted"] = adopt;
      log(fmt("advisor round %d: %d -> %d routed%s", round, res.routed, next.res.routed, adopt ? " (the advised run's result is kept)" : " (no gain: the earlier result stands)"));
      for (auto& row : next.rows) variant_rows.push_back(std::move(row));
      previous = ap.report;
      previous["routed_after"] = next.res.routed;
      previous["routed_before"] = res.routed;
      if (adopt) {
        res = std::move(next.res);
        ran = std::move(next.ran);
        best_index = next.best_index;
        best_name = std::move(next.best_name);
        best_from_rescue = false;
      }
      advisor_rounds.push_back(rj);
      if (opt.sink) opt.sink->publish(server::stage("advisor", "end", fmt("%d routed", res.routed)));
      if (res.routed >= res.connections) break;
    }
  }
  if (!advisor_rounds.empty()) {
    if (advice_summary.is_null()) advice_summary = nlohmann::json::object();
    advice_summary["advisor"] = {{"program", job.advisor.substr(0, job.advisor.find_first_of(" \t"))}, {"rounds", advisor_rounds}};
  }
  if (kb) {
    // A rescue that won is not a plain variant's win: the plain variants that ran are recorded with no winner among them.
    kb->record_run(feat, name, unadvised_only(best_from_rescue ? plain_ran : ran), best_from_rescue || best_index >= route::kAdvisedIndex ? -1 : best_index,
                   res.routed, res.connections, res.seconds);
    std::vector<learn::FailedConnection> failed;
    for (const auto& u : res.unrouted) failed.push_back({u.net, u.a, u.b, 1});
    kb->record_failures(feat.hash, failed);
  }
  // Repair windows (issue #56, doc 05 §75, D172): connections still open are tried again with the unlocked copper near them lifted.
  nlohmann::json repair_summary;
  std::optional<model::Board> board_before_repair;  // the input as read, for the report's DRC "before" when the repair lifted some of it
  nlohmann::json removed_items;                      // the input's tracks and vias the repair lifted, in the --emit-items layout
  route::RouteResult gone_input;                     // the same copper as items
  int islands_cut = 0;                               // groups of copper that joined no pad after the run, taken off (D198)
  if (job.repair != "off" && (job.repair == "on" || input_copper) && res.routed < res.connections && job.time_total_s > 0 && total_left() < kMinStage)
    log(fmt("repair: skipped, --time-total (%.0f s) is used up", job.time_total_s));
  else if (job.repair != "off" && (job.repair == "on" || input_copper) && res.routed < res.connections) {
    live::field("stage", "repair windows");
    if (opt.sink) opt.sink->publish(server::stage("repair", "begin", fmt("%d connections open", res.connections - res.routed)));
    passes::RepairOptions ro = job.repair_opt;
    for (const auto& [a, b2] : opt.pair_nets) ro.keep_nets.push_back(a), ro.keep_nets.push_back(b2);
    if (opt.diff_pairs) {
      const drc::RuleEngine re(*route_board, rules);
      for (const auto& [a, b2] : route::named_pairs(*route_board, re)) ro.keep_nets.push_back(a), ro.keep_nets.push_back(b2);
    }
    for (const auto& g : opt.buses) ro.keep_nets.insert(ro.keep_nets.end(), g.nets.begin(), g.nets.end());
    if (ro.time_limit_s <= 0) ro.time_limit_s = opt.time_limit_s;
    ro.time_limit_s = std::max(cap(ro.time_limit_s), 0.0);
    log(fmt("repair: %d of %d connections are open; lifting the unlocked copper within %s mm of each and routing again (%ld work per attempt)",
            res.connections - res.routed, res.connections, [&] {
              std::string r;
              for (const double x : ro.radii_mm) r += (r.empty() ? "" : ", ") + fmt("%g", x);
              return r;
            }().c_str(), ro.step_work));
    ro.threads = job.threads;
    const auto rep = passes::repair_open(*route_board, rules, res, opt, ro, log);
    all_work.phase[static_cast<std::size_t>(route::WorkPhase::Cleanup)].expansions += rep.work;
    repair_summary = rep.summary();
    if (rep.changed) {
      board_before_repair = lb.board;
      // The lifted copper of the input, for --emit-items (the KiCad plugin removes it from the open board in the same commit).
      for (const int i : rep.ripped_tracks) gone_input.tracks.push_back(lb.board.tracks[static_cast<std::size_t>(i)]);
      for (const int i : rep.ripped_vias) gone_input.vias.push_back(lb.board.vias[static_cast<std::size_t>(i)]);
      removed_items = items_json(lb.board, gone_input);
      // The lifted copper of the input leaves the document and the models (route_board is lb.board or a copy of it with rule areas
      // added, so their track and via indices agree).
      model::Board* models[2] = {&lb.board, route_board == &with_rules ? &with_rules : nullptr};
      for (const int i : rep.ripped_tracks)
        if (lb.board.tracks[static_cast<std::size_t>(i)].node != sexpr::kNoNode) lb.doc.remove(lb.board.tracks[static_cast<std::size_t>(i)].node);
      for (const int i : rep.ripped_vias)
        if (lb.board.vias[static_cast<std::size_t>(i)].node != sexpr::kNoNode) lb.doc.remove(lb.board.vias[static_cast<std::size_t>(i)].node);
      for (model::Board* m : models) {
        if (!m) continue;
        for (auto it = rep.ripped_tracks.rbegin(); it != rep.ripped_tracks.rend(); ++it) m->tracks.erase(m->tracks.begin() + *it);
        for (auto it = rep.ripped_vias.rbegin(); it != rep.ripped_vias.rend(); ++it) m->vias.erase(m->vias.begin() + *it);
      }
      res.tracks = rep.tracks;
      res.vias = rep.vias;
      res.routed = std::clamp(res.routed + rep.open_before - rep.open_after, 0, res.connections);
      res.unrouted = rep.unrouted;
      res.failures = rep.failures;
      res.conn_routes.clear();  // no longer the copper of the routes of one plan
    }
    log(fmt("repair: %d attempts, %d kept: open %d -> %d; %zu tracks and %zu vias of the input lifted (%.1f s)", static_cast<int>(rep.steps.size()),
            repair_summary["kept"].get<int>(), rep.open_before, rep.open_after, rep.ripped_tracks.size(), rep.ripped_vias.size(), rep.seconds));
    if (opt.sink) opt.sink->publish(server::stage("repair", "end", fmt("open %d -> %d", rep.open_before, rep.open_after)));
    route_t0 = std::chrono::steady_clock::now();  // the repair had a time limit of its own; the refill repair below gets its own too
  }
  // Copper the run left joined to no pad (doc 20 §2.14, D198): a piece of a route whose other part was lifted, here or in an earlier
  // rung of `route --finish`. The router counts pads and calls the board complete; KiCad reports the piece as unconnected.
  if (!job.keep_islands) {
    const model::Board& before = board_before_repair ? *board_before_repair : lb.board;
    const auto cut = passes::padless_islands(before, lb.board, res.tracks, res.vias);
    if (cut.any()) {
      islands_cut = cut.islands;
      std::size_t new_gone = 0;
      if (!cut.base_tracks.empty() || !cut.base_vias.empty()) {
        if (!board_before_repair) board_before_repair = lb.board;
        for (const int i : cut.base_tracks) gone_input.tracks.push_back(lb.board.tracks[static_cast<std::size_t>(i)]);
        for (const int i : cut.base_vias) gone_input.vias.push_back(lb.board.vias[static_cast<std::size_t>(i)]);
        removed_items = items_json(lb.board, gone_input);
        model::Board* models[2] = {&lb.board, route_board == &with_rules ? &with_rules : nullptr};
        for (const int i : cut.base_tracks)
          if (lb.board.tracks[static_cast<std::size_t>(i)].node != sexpr::kNoNode) lb.doc.remove(lb.board.tracks[static_cast<std::size_t>(i)].node);
        for (const int i : cut.base_vias)
          if (lb.board.vias[static_cast<std::size_t>(i)].node != sexpr::kNoNode) lb.doc.remove(lb.board.vias[static_cast<std::size_t>(i)].node);
        for (model::Board* m : models) {
          if (!m) continue;
          for (auto it = cut.base_tracks.rbegin(); it != cut.base_tracks.rend(); ++it) m->tracks.erase(m->tracks.begin() + *it);
          for (auto it = cut.base_vias.rbegin(); it != cut.base_vias.rend(); ++it) m->vias.erase(m->vias.begin() + *it);
        }
      }
      std::vector<model::Track> kt;
      std::vector<model::Via> kv;
      for (std::size_t i = 0; i < res.tracks.size(); ++i)
        if (!cut.new_track_cut[i]) kt.push_back(res.tracks[i]);
      for (std::size_t i = 0; i < res.vias.size(); ++i)
        if (!cut.new_via_cut[i]) kv.push_back(res.vias[i]);
      new_gone = res.tracks.size() - kt.size() + res.vias.size() - kv.size();
      if (new_gone > 0) {
        res.tracks = std::move(kt);
        res.vias = std::move(kv);
        res.conn_routes.clear();  // no longer the copper of the routes of one plan
      }
      log(fmt("%d pieces of copper that joined no pad taken off: %zu tracks and vias of the input, %zu of this run", cut.islands,
              cut.base_tracks.size() + cut.base_vias.size(), new_gone));
    }
  }
  // Soft zones (doc 05 §36): the router cut through stale fills and trusted them for connectivity. Refill them for
  // the new copper as KiCad will, count what is still unconnected, and route those connections again with the
  // refilled fills as fixed copper (pass 2, its own budget equal to the first pass's).
  // Cache the last refilled board + exact copper snapshot so post-route write, return-path and critical audits
  // do not repeat expensive Clipper2 zone refills on the exact same board.
  struct RefillCache {
    bool valid = false;
    const model::Board* base = nullptr;
    std::vector<model::Track> tracks;
    std::vector<model::Via> vias;
    model::Board board;
    int zones = 0;

    bool matches(const model::Board* b, const std::vector<model::Track>& ts, const std::vector<model::Via>& vs) const {
      if (!valid || base != b || tracks.size() != ts.size() || vias.size() != vs.size()) return false;
      for (std::size_t i = 0; i < ts.size(); ++i)
        if (tracks[i].a != ts[i].a || tracks[i].b != ts[i].b || tracks[i].width != ts[i].width ||
            tracks[i].layer != ts[i].layer || tracks[i].net != ts[i].net)
          return false;
      for (std::size_t i = 0; i < vs.size(); ++i)
        if (vias[i].pos != vs[i].pos || vias[i].size != vs[i].size || vias[i].drill != vs[i].drill ||
            vias[i].layer_top != vs[i].layer_top || vias[i].layer_bottom != vs[i].layer_bottom ||
            vias[i].net != vs[i].net || vias[i].type != vs[i].type)
          return false;
      return true;
    }
    void store(const model::Board* b, const std::vector<model::Track>& ts, const std::vector<model::Via>& vs,
               const model::Board& refilled, int nzones) {
      base = b;
      tracks = ts;
      vias = vs;
      board = refilled;
      zones = nzones;
      valid = true;
    }
  } refill_cache;
  nlohmann::json refill_summary;
  int unconnected_after_refill = -1;
  if (opt.soft_zones) {
    live::field("stage", "soft zones: refill and pass 2");
    model::Board routed = *route_board;
    auto add_copper = [](model::Board& b, const route::RouteResult& r) {
      b.tracks.insert(b.tracks.end(), r.tracks.begin(), r.tracks.end());
      b.vias.insert(b.vias.end(), r.vias.begin(), r.vias.end());
    };
    auto unconnected = [&](const model::Board& b) {
      drc::DrcOptions d;
      d.connectivity_only = true;
      d.dangling = false;
      return static_cast<int>(drc::run_drc(b, rules, d).unconnected.size());
    };
    add_copper(routed, res);
    auto rf = drc::refill_zones(routed, rules);
    model::Board filled_now = rf.board;  // the refilled board for the copper res holds (judged for thermal reliefs below)
    refill_cache.store(route_board, res.tracks, res.vias, filled_now, rf.zones);
    for (const auto& w : rf.warnings) log("warning: " + w);
    const int before = unconnected(rf.board);
    log(fmt("soft zones: after refilling %d zones, %d items unconnected", rf.zones, before));
    refill_summary = {{"zones", rf.zones}, {"unconnected", before}, {"warnings", rf.warnings}};
    unconnected_after_refill = before;
    // The repair has the first pass's work budget but only what is left of the time limit (rule 5).
    const double time_left = cap(opt.time_limit_s - std::chrono::duration<double>(std::chrono::steady_clock::now() - route_t0).count());
    if (before > 0 && job.refill_repair && time_left <= 0) log("refill repair: skipped, the time limit is used up");
    if (before > 0 && job.refill_repair && time_left > 0) {
      route::RouterOptions o2 = opt;
      o2.soft_zones = false;
      o2.sink = nullptr;
      o2.time_limit_s = time_left;
      const auto r2 = route::Router(rf.board, rules, o2).run();
      log(fmt("refill repair: routed %d/%d connections, %zu tracks, %zu vias, %ld expansions", r2.routed, r2.connections, r2.tracks.size(),
              r2.vias.size(), r2.expansions));
      // The repair's copper changes the fills once more. It is kept only if the count after that refill is lower
      // (rule 4); otherwise the first pass stands.
      if (r2.tracks.empty() && r2.vias.empty()) {
        log(fmt("refill repair: %d items unconnected after refilling again (no better: repair discarded)", before));
        refill_summary["repair"] = {{"connections", r2.connections}, {"routed", r2.routed}, {"tracks", r2.tracks.size()},
                                    {"vias", r2.vias.size()}, {"expansions", r2.expansions}, {"unconnected", before}, {"kept", false}};
      } else {
        add_copper(routed, r2);
        auto rf2 = drc::refill_zones(routed, rules);
        model::Board refilled_again = std::move(rf2.board);
        const int after = unconnected(refilled_again);
        bool kept = after < before;
        bool lengths_kept = true;
        if (kept) {
          auto t1 = res.tracks;
          auto v1 = res.vias;
          t1.insert(t1.end(), r2.tracks.begin(), r2.tracks.end());
          v1.insert(v1.end(), r2.vias.begin(), r2.vias.end());
          kept = lengths_kept = lengths_no_worse(res.tracks, res.vias, t1, v1);
        }
        log(fmt("refill repair: %d items unconnected after refilling again%s", after,
                kept ? "" : lengths_kept ? " (no better: repair discarded)" : " (a net is further outside its length or skew rule: repair discarded)"));
        if (kept) {
          res.tracks.insert(res.tracks.end(), r2.tracks.begin(), r2.tracks.end());
          res.vias.insert(res.vias.end(), r2.vias.begin(), r2.vias.end());
          unconnected_after_refill = after;
          filled_now = std::move(refilled_again);
          refill_cache.store(route_board, res.tracks, res.vias, filled_now, rf2.zones);
        }
        refill_summary["repair"] = {{"connections", r2.connections}, {"routed", r2.routed}, {"tracks", r2.tracks.size()},
                                    {"vias", r2.vias.size()}, {"expansions", r2.expansions}, {"unconnected", after}, {"kept", kept}};
      }
    }
    // Thermal reliefs (KiCad's starved_thermal). New copper of other nets can cut a pad's spokes off the pour, or leave them
    // in an island only that pad reaches: the soak of 2026-10-25 found six on interf_u, which the unconnected count above
    // cannot see. They are named in the log and the summary, and repaired pad by pad where new copper crosses the spokes.
    std::set<std::pair<int, int>> starved_before;  // (pad, layer) the input board already has
    bool before_known = false;
    auto starved_new = [&](const model::Board& filled) {
      std::vector<drc::StarvedThermal> found = drc::starved_thermals(filled, rules), fresh;
      if (!found.empty() && !before_known) {
        for (const auto& s : drc::starved_thermals(drc::refill_zones(*route_board, rules).board, rules)) starved_before.insert({s.pad, s.layer});
        before_known = true;
      }
      for (const auto& s : found)
        if (!starved_before.count({s.pad, s.layer})) fresh.push_back(s);
      return fresh;
    };
    const auto starved = starved_new(filled_now);
    int starved_after = static_cast<int>(starved.size());
    std::vector<drc::StarvedThermal> starved_now = starved;  // what is starved after the repair below (the summary names them)
    if (!starved.empty()) {
      std::string pads;
      for (const auto& s : starved) {
        const auto& pad = route_board->pads[static_cast<std::size_t>(s.pad)];
        pads += fmt("%s%s.%s", pads.empty() ? "" : ", ", pad.footprint >= 0 ? route_board->footprints[static_cast<std::size_t>(pad.footprint)].reference.c_str() : "",
                    pad.number.c_str());
      }
      log(fmt("thermal reliefs: %zu starved by the new copper (%s)", starved.size(), pads.c_str()));
      const double thermal_time = cap(opt.time_limit_s - std::chrono::duration<double>(std::chrono::steady_clock::now() - route_t0).count());
      if (job.refill_repair && thermal_time <= 0) log("thermal repair: skipped, the time limit is used up");
      if (job.refill_repair && thermal_time > 0) {
        const Coord clearance = std::max(rules.minimums.clearance, rules.classes.empty() ? Coord{0} : rules.default_class().clearance);
        auto touches = [](const std::vector<model::Zone>& ks, const geom::Shape& sh, model::LayerMask layers) {
          return std::any_of(ks.begin(), ks.end(), [&](const model::Zone& k) {
            return (k.copper & layers) && geom::closer_than(sh, geom::Shape::polygon(k.outline.front(), 0), 1);
          });
        };
        auto via_layers = [](const model::Via& v) { return ((model::LayerMask{2} << v.layer_bottom) - 1) & ~(model::layer_bit(v.layer_top) - 1); };
        auto nets_into = [&](const std::vector<model::Zone>& ks) {
          std::set<model::NetId> n;
          for (const auto& t : res.tracks)
            if (touches(ks, geom::Shape::segment(t.a, t.b, t.width / 2), model::layer_bit(t.layer))) n.insert(t.net);
          for (const auto& v : res.vias)
            if (touches(ks, geom::Shape::point(v.pos, v.size / 2), via_layers(v))) n.insert(v.net);
          return n;
        };
        // Keep-outs per starved pad: as many of its spokes as the board asks for (those the fewest new nets cross), each with a
        // minimum-width band of pour beside it, stopping short of other nets' pads so those stay reachable on this layer.
        std::vector<std::vector<model::Zone>> lanes_of(starved.size());
        std::vector<model::Zone> keepouts;
        for (std::size_t i = 0; i < starved.size(); ++i) {
          const auto& s = starved[i];
          const auto& pad = route_board->pads[static_cast<std::size_t>(s.pad)];
          const auto& zone = route_board->zones[static_cast<std::size_t>(s.zone)];
          const geom::Box near = geom::Box{pad.pos.x, pad.pos.y, pad.pos.x, pad.pos.y}.inflated(10'000'000);
          geom::Rings others;
          for (const auto& p : route_board->pads)
            if (p.net != pad.net && (p.copper & model::layer_bit(s.layer)))
              for (const auto& sh : drc::pad_shapes(p))
                if (sh.box.intersects(near))
                  for (auto& r : geom::shape_rings(sh, clearance, 5'000)) others.push_back(std::move(r));
          std::vector<std::pair<std::size_t, std::vector<model::Zone>>> spoke_lanes;  // (nets crossing it, keep-outs)
          for (auto& ring : drc::thermal_spokes(pad, zone)) {
            geom::Rings lane = geom::offset(geom::Rings{std::move(ring)}, zone.min_thickness + clearance, geom::Corners::Chamfer, 5'000);
            if (!others.empty()) lane = geom::subtract(lane, others);
            std::vector<model::Zone> ks;
            for (auto& poly : geom::polygons(lane)) {
              model::Zone k;
              k.rule_area = k.keepout_tracks = k.keepout_vias = true;
              k.copper = model::layer_bit(s.layer);
              k.outline = {std::move(poly.outer)};
              ks.push_back(std::move(k));
            }
            spoke_lanes.push_back({nets_into(ks).size(), std::move(ks)});
          }
          std::stable_sort(spoke_lanes.begin(), spoke_lanes.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
          const std::size_t need = spoke_lanes.size();
          for (std::size_t k = 0; k < need; ++k)
            for (auto& z : spoke_lanes[k].second) {
              lanes_of[i].push_back(z);
              keepouts.push_back(std::move(z));
            }
        }
        // One transaction per starved pad, in pad order: the nets whose new copper crosses its lanes lose their new copper
        // and are routed again (alone: the other nets are skipped) with every starved pad's lanes kept out. Kept only if
        // fewer reliefs are starved and nothing more is unconnected after a refill (rule 4). Ripping all such nets at once
        // cured interf_u's seven reliefs but lost seven connections.
        int u_cur = unconnected_after_refill;
        int s_cur = static_cast<int>(starved.size());
        int tried = 0, kept_pads = 0;
        std::size_t ripped = 0;
        for (std::size_t i = 0; i < starved.size() && s_cur > 0; ++i) {
          const double left = cap(opt.time_limit_s - std::chrono::duration<double>(std::chrono::steady_clock::now() - route_t0).count());
          if (left <= 0) {
            log("thermal repair: stopped, the time limit is used up");
            break;
          }
          const std::set<model::NetId> rip = nets_into(lanes_of[i]);
          if (rip.empty()) continue;  // spokes cut off further away: nothing of this pad's to move
          ++tried;
          route::RouteResult kept;
          for (const auto& t : res.tracks)
            if (!rip.count(t.net)) kept.tracks.push_back(t);
          for (const auto& v : res.vias)
            if (!rip.count(v.net)) kept.vias.push_back(v);
          model::Board b3 = *route_board;
          add_copper(b3, kept);
          model::Board b3f = drc::refill_zones(b3, rules).board;
          b3f.zones.insert(b3f.zones.end(), keepouts.begin(), keepouts.end());
          route::RouterOptions o3 = opt;
          o3.soft_zones = false;
          o3.sink = nullptr;
          o3.time_limit_s = left;
          for (const auto& n : route_board->nets)
            if (n.id > 0 && !rip.count(n.id)) o3.skip_nets.push_back(n.name);
          const auto r3 = route::Router(b3f, rules, o3).run();
          add_copper(b3, r3);
          const model::Board judged = drc::refill_zones(b3, rules).board;
          auto st3 = starved_new(judged);
          const int u3 = unconnected(judged), s3 = static_cast<int>(st3.size());
          kept.tracks.insert(kept.tracks.end(), r3.tracks.begin(), r3.tracks.end());
          kept.vias.insert(kept.vias.end(), r3.vias.begin(), r3.vias.end());
          if (s3 < s_cur && u3 <= u_cur && lengths_no_worse(res.tracks, res.vias, kept.tracks, kept.vias)) {
            starved_now = std::move(st3);
            res.tracks = std::move(kept.tracks);
            res.vias = std::move(kept.vias);
            u_cur = u3;
            s_cur = s3;
            ++kept_pads;
            ripped += rip.size();
          }
        }
        log(fmt("thermal repair: %d of %d pads repaired (%zu nets routed again); %d starved and %d unconnected after refilling", kept_pads, tried, ripped,
                s_cur, u_cur));
        if (kept_pads > 0) unconnected_after_refill = u_cur;
        starved_after = s_cur;
        refill_summary["thermal_repair"] = {{"starved", starved.size()}, {"pads_tried", tried}, {"pads_repaired", kept_pads}, {"nets_rerouted", ripped},
                                            {"starved_after", s_cur}, {"unconnected", u_cur}};
      }
    }
    // Island repair (doc 18 §23 H5, D202): what is still unconnected after the refill is mostly a pad left in a pour island that holds
    // no other copper of its net (SOM-C1: Q1.1 and R66.2 in F.Cu GND islands). The refill repair above routes those connections with
    // the fills fixed and every other net's copper in place, so the island stays shut. The repair windows (D172, D195) lift this run's
    // copper near each open connection and route again, on the refilled board, the fills trusted for connectivity as in pass 1. The
    // input's own copper is locked for this step (its indices belong to the document). Kept only if fewer items are unconnected after
    // a refill, no thermal relief more is starved and no net is further outside its length rule (rule 4).
    // First, with --stitch-vias islands, the cheap fix: one via into each stranded piece where the net's main fill lies under it.
    if (unconnected_after_refill > 0 && stitch_islands) {
      passes::StitchOptions so;
      so.islands = true;
      so.work_limit = job.pass_work;
      model::Board bd = *route_board;
      add_copper(bd, res);
      const auto sr = passes::stitch_vias(bd, rules, so);
      if (!sr.vias.empty()) {
        model::Board b5 = *route_board;
        route::RouteResult with;
        with.tracks = res.tracks;
        with.vias = res.vias;
        with.vias.insert(with.vias.end(), sr.vias.begin(), sr.vias.end());
        add_copper(b5, with);
        const model::Board judged = drc::refill_zones(b5, rules).board;
        const int u5 = unconnected(judged), s5 = static_cast<int>(starved_new(judged).size());
        const bool kept = u5 < unconnected_after_refill && s5 <= starved_after;
        log(fmt("island stitching: %d pieces with a pad cut off from their net, %d vias; %d -> %d items unconnected after refilling%s "
                "(%d without a site; %d sites tried: %d too close to a new via, %d by text, %d by the via check, %d by other fills)",
                sr.islands, static_cast<int>(sr.vias.size()), unconnected_after_refill, u5, kept ? "" : " (not better: discarded)",
                sr.island_no_site, sr.island_sites, sr.island_rejected[0], sr.island_rejected[1], sr.island_rejected[2], sr.island_rejected[3]));
        refill_summary["island_stitching"] = {{"islands", sr.islands}, {"vias", sr.vias.size()}, {"unconnected", u5}, {"kept", kept}};
        if (kept) {
          res.vias = std::move(with.vias);
          unconnected_after_refill = u5;
          starved_after = s5;
        }
      }
    }
    if (unconnected_after_refill > 0 && job.island_repair && job.repair != "off" && (job.repair == "on" || input_copper)) {
      // Its own time limit, as the repair windows have (rule 5: the work budgets decide; time only stops the job).
      // 0 = no limit, as for the repair windows above.
      const double left = std::max(cap(job.repair_opt.time_limit_s > 0 ? job.repair_opt.time_limit_s : opt.time_limit_s), 0.0);
      if (job.time_total_s > 0 && total_left() < kMinStage) {
        log("island repair: skipped, --time-total is used up");
      } else {
        live::field("stage", "island repair");
        model::Board base;
        const std::size_t n_in_t = route_board->tracks.size(), n_in_v = route_board->vias.size();
        if (refill_cache.matches(route_board, res.tracks, res.vias)) {
          base = refill_cache.board;
          for (std::size_t i = 0; i < n_in_t; ++i) base.tracks[i].locked = true;
          for (std::size_t i = 0; i < n_in_v; ++i) base.vias[i].locked = true;
        } else {
          base = *route_board;
          for (auto& t : base.tracks) t.locked = true;
          for (auto& v : base.vias) v.locked = true;
          add_copper(base, res);
          base = drc::refill_zones(base, rules).board;
        }
        route::RouterOptions o4 = opt;
        o4.soft_zones = true;
        o4.sink = nullptr;
        o4.time_limit_s = left > 0 ? left : opt.time_limit_s;
        const auto r4 = route::Router(base, rules, o4).run();
        const int open4 = r4.connections - r4.routed;
        log(fmt("island repair: %d of %d connections open on the refilled board", open4, r4.connections));
        if (open4 > 0) {
          passes::RepairOptions ro = job.repair_opt;
          ro.time_limit_s = left;
          ro.threads = job.threads;
          const auto rep = passes::repair_open(base, rules, r4, o4, ro, log);
          all_work.phase[static_cast<std::size_t>(route::WorkPhase::Cleanup)].expansions += rep.work;
          log(fmt("island repair: %d attempts, open %d -> %d (%.1f s)", static_cast<int>(rep.steps.size()), rep.open_before, rep.open_after, rep.seconds));
          if (rep.changed) {
            route::RouteResult cand;
            std::vector<char> gone_t(res.tracks.size(), 0), gone_v(res.vias.size(), 0);
            bool input_lifted = false;
            for (const int i : rep.ripped_tracks) {
              if (static_cast<std::size_t>(i) < n_in_t) input_lifted = true;
              else gone_t[static_cast<std::size_t>(i) - n_in_t] = 1;
            }
            for (const int i : rep.ripped_vias) {
              if (static_cast<std::size_t>(i) < n_in_v) input_lifted = true;
              else gone_v[static_cast<std::size_t>(i) - n_in_v] = 1;
            }
            for (std::size_t i = 0; i < res.tracks.size(); ++i)
              if (!gone_t[i]) cand.tracks.push_back(res.tracks[i]);
            for (std::size_t i = 0; i < res.vias.size(); ++i)
              if (!gone_v[i]) cand.vias.push_back(res.vias[i]);
            cand.tracks.insert(cand.tracks.end(), rep.tracks.begin(), rep.tracks.end());
            cand.vias.insert(cand.vias.end(), rep.vias.begin(), rep.vias.end());
            model::Board b4 = *route_board;
            add_copper(b4, cand);
            model::Board judged = drc::refill_zones(b4, rules).board;
            const int u4 = unconnected(judged);
            const int s4 = static_cast<int>(starved_new(judged).size());
            const bool kept = !input_lifted && u4 < unconnected_after_refill && s4 <= starved_after &&
                              lengths_no_worse(res.tracks, res.vias, cand.tracks, cand.vias);
            log(fmt("island repair: %d -> %d items unconnected after refilling%s", unconnected_after_refill, u4, kept ? "" : " (not better: discarded)"));
            refill_summary["island_repair"] = {{"open", open4}, {"attempts", rep.steps.size()}, {"unconnected_before", unconnected_after_refill},
                                               {"unconnected", u4}, {"kept", kept}};
            if (kept) {
              res.tracks = std::move(cand.tracks);
              res.vias = std::move(cand.vias);
              res.conn_routes.clear();
              unconnected_after_refill = u4;
              starved_after = s4;
            }
          }
        }
      }
    }
    refill_summary["starved_thermals"] = starved_after;
    {
      // The pads, as KiCad's DRC will name them (starved_thermal): tracemaker's DRC of the report does not check thermal reliefs.
      nlohmann::json names = nlohmann::json::array();
      for (const auto& st : starved_now) {
        const auto& pad = route_board->pads[static_cast<std::size_t>(st.pad)];
        names.push_back({{"pad", fmt("%s.%s", pad.footprint >= 0 ? route_board->footprints[static_cast<std::size_t>(pad.footprint)].reference.c_str() : "", pad.number.c_str())},
                         {"layer", route_board->copper_name(st.layer)}, {"net", route_board->nets[static_cast<std::size_t>(pad.net)].name},
                         {"x_mm", std::round(nm_to_mm(pad.pos.x) * 1000) / 1000}, {"y_mm", std::round(nm_to_mm(pad.pos.y) * 1000) / 1000}});
      }
      refill_summary["starved_thermal_pads"] = names;
    }
    out.unconnected_after_refill = unconnected_after_refill;
  }
  // After-route passes (doc 05 §39). Each works on the routed copper as a transaction: its result is judged by
  // the number of unconnected items (after a refill when fills are soft or vias were added) and dropped if that
  // number went up.
  nlohmann::json widen_summary, stitch_summary, octilinear_summary, gloss_summary, power_via_summary, crosstalk_summary,
      decap_via_summary, edge_fence_summary, thermal_via_summary, layout_audit_summary;
  if (!pre_tracks.empty() || !pre_vias.empty()) {
    // Restore original route_board and include pre-route copper in res.tracks/res.vias for post-route passes and output.
    route_board = orig_route_board;
    res.tracks.insert(res.tracks.begin(), pre_tracks.begin(), pre_tracks.end());
    res.vias.insert(res.vias.begin(), pre_vias.begin(), pre_vias.end());
  }
  bool plane_zones = false;
  for (const auto& z : route_board->zones) plane_zones = plane_zones || (!z.rule_area && z.net > 0);
  const bool si_stitch = job.si_rules && job.si_stitch && !critical.empty() && plane_zones && route_board->copper_count() > 1;
  int si_missing_before = 0;
  live::field("stage", fmt("after-route passes (%d of %d routed)", res.routed, res.connections));
  {
    // Unconnected items per net (keyed by the report's text, which names the net), and all of them under "".
    using Unconnected = std::map<std::string, int>;
    struct JudgeEntry {
      bool valid = false;
      bool refill = false;
      std::vector<model::Track> tracks;
      std::vector<model::Via> vias;
      Unconnected result;
      bool has_board = false;
      model::Board board;
      int zones = 0;
      bool matches(const std::vector<model::Track>& ts, const std::vector<model::Via>& vs, bool rf) const {
        if (!valid || refill != rf || tracks.size() != ts.size() || vias.size() != vs.size()) return false;
        for (std::size_t i = 0; i < ts.size(); ++i)
          if (tracks[i].a != ts[i].a || tracks[i].b != ts[i].b || tracks[i].width != ts[i].width ||
              tracks[i].layer != ts[i].layer || tracks[i].net != ts[i].net)
            return false;
        for (std::size_t i = 0; i < vs.size(); ++i)
          if (vias[i].pos != vs[i].pos || vias[i].size != vs[i].size || vias[i].drill != vs[i].drill ||
              vias[i].layer_top != vs[i].layer_top || vias[i].layer_bottom != vs[i].layer_bottom ||
              vias[i].net != vs[i].net || vias[i].type != vs[i].type)
            return false;
        return true;
      }
    };
    JudgeEntry judge_cache[2];
    int judge_slot = 0;
    auto judge = [&](const std::vector<model::Track>& tracks, const std::vector<model::Via>& vias, bool refill) {
      for (const auto& e : judge_cache)
        if (e.matches(tracks, vias, refill)) return e.result;
      drc::DrcOptions d;
      d.connectivity_only = true;
      d.dangling = false;
      Unconnected n;
      n[""] = 0;
      const model::Board* use_bd = nullptr;
      model::Board tmp_bd;
      int nzones = 0;
      bool store_board = false;
      if (refill && refill_cache.matches(route_board, tracks, vias)) {
        use_bd = &refill_cache.board;
      } else {
        tmp_bd = *route_board;
        tmp_bd.tracks.insert(tmp_bd.tracks.end(), tracks.begin(), tracks.end());
        tmp_bd.vias.insert(tmp_bd.vias.end(), vias.begin(), vias.end());
        if (refill) {
          auto rf = drc::refill_zones(tmp_bd, rules);
          tmp_bd = std::move(rf.board);
          nzones = rf.zones;
          store_board = true;
        }
        use_bd = &tmp_bd;
      }
      for (const auto& v : drc::run_drc(*use_bd, rules, d).unconnected) ++n[v.description], ++n[""];
      // A wider track or a stitching via must not starve a thermal relief either (KiCad's starved_thermal).
      if (refill) n["starved thermal reliefs"] = static_cast<int>(drc::starved_thermals(*use_bd, rules).size());
      auto& slot = judge_cache[judge_slot ^= 1];
      slot.valid = true;
      slot.refill = refill;
      slot.tracks = tracks;
      slot.vias = vias;
      slot.result = n;
      slot.has_board = store_board;
      if (store_board) {
        slot.board = std::move(tmp_bd);
        slot.zones = nzones;
      }
      return n;
    };
    // No net may have more unconnected items with a pass's result than without it. The total alone would let a
    // connection the pass made in one net (a stitching via that ties a loose piece of its plane) hide one it broke
    // in another.
    auto no_worse = [](const Unconnected& without, const Unconnected& with) {
      for (const auto& [net, n] : with) {
        const auto it = without.find(net);
        if (n > (it == without.end() ? 0 : it->second)) return false;
      }
      return true;
    };
    auto mm = [](Coord v) { return fmt("%.3f", nm_to_mm(v)); };
    if (!wide_floor.empty()) {  // tracks routed wide (D184) are necked to the pads they end in before anything is topped up
      const int necks = passes::neck_at_pads(*route_board, res.tracks, wide_floor);
      int wide_tracks = 0;
      for (const auto& t : res.tracks)
        wide_tracks += static_cast<std::size_t>(t.net) < wide_floor.size() && wide_floor[static_cast<std::size_t>(t.net)] > 0 && t.width > wide_floor[static_cast<std::size_t>(t.net)];
      log(fmt("power widths: %d tracks wider than their class, %d necks at pads", wide_tracks, necks));
    }
    // Nets whose exact tuned geometry must not be altered by post-route cleanup passes (#60).
    std::vector<model::NetId> protected_tuned_nets;
    {
      std::set<model::NetId> pset;
      const drc::RuleEngine re(lb.board, rules);
      auto pairs = opt.diff_pairs ? route::named_pairs(lb.board, re) : std::vector<std::pair<model::NetId, model::NetId>>{};
      pairs.insert(pairs.end(), opt.pair_nets.begin(), opt.pair_nets.end());
      for (const auto& [a, b2] : pairs) pset.insert(a), pset.insert(b2);
      for (const auto& bg : bus_groups)
        if (bg.skew_limit > 0) pset.insert(bg.members.begin(), bg.members.end());
      for (const auto& xg : opt.xsignal_groups)
        if (xg.skew_limit > 0) {
          for (const auto& path : xg.members) pset.insert(path.nets.begin(), path.nets.end());
        }
      for (std::size_t ni = 1; ni < lb.board.nets.size(); ++ni) {
        const auto nid = static_cast<model::NetId>(ni);
        if (re.net_constraint(nid, "length") || re.net_constraint(nid, "skew")) pset.insert(nid);
      }
      protected_tuned_nets.assign(pset.begin(), pset.end());
    }
    if (job.octilinear) {  // before widening: the doglegs are checked at the widths they were routed at, then widened like any track
      passes::OctilinearOptions oo;
      oo.soft_zones = opt.soft_zones;
      oo.work_limit = job.pass_work;
      oo.min_leg_widths = job.octilinear_min_leg;
      oo.skip_nets = protected_tuned_nets;
      auto straight = res.tracks;
      const auto orr = passes::octilinear_tracks(*route_board, rules, straight, res.vias, oo);
      bool kept = orr.replaced > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(straight, res.vias, opt.soft_zones));
      log(fmt("octilinear: %d of %d off-angle tracks replaced by doglegs (%d with no room, %d with a short leg, %d with an acute corner), %ld checks%s%s",
              orr.replaced, orr.off_angle, orr.no_room, orr.short_leg, orr.acute, orr.checks, orr.out_of_work ? " (work budget used up)" : "",
              orr.replaced > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      octilinear_summary = {{"off_angle", orr.off_angle}, {"replaced", kept ? orr.replaced : 0}, {"no_room", orr.no_room}, {"short_leg", orr.short_leg},
                            {"acute", orr.acute}, {"checks", orr.checks}, {"kept", kept}};
      if (kept) res.tracks = std::move(straight);
    }
    if (job.gloss) {
      passes::GlossOptions go;
      go.soft_zones = opt.soft_zones;
      go.work_limit = job.pass_work;
      go.skip_nets = protected_tuned_nets;
      auto gtracks = res.tracks;
      auto gvias = res.vias;
      const auto gr = passes::gloss_routes(*route_board, rules, gtracks, gvias, go);
      const bool any_change = gr.vias_removed > 0 || gr.segments_merged > 0 || gr.jogs_straightened > 0 || gr.tracks_centered > 0;
      bool kept = any_change;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(gtracks, gvias, opt.soft_zones));
      log(fmt("gloss: %d vias removed (%d tracks moved layer), %d collinear merged, %d jogs straightened, %d tracks centered (%ld checks)%s%s",
              gr.vias_removed, gr.tracks_moved_layer, gr.segments_merged, gr.jogs_straightened, gr.tracks_centered, gr.checks,
              gr.out_of_work ? " (work budget used up)" : "",
              any_change && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      gloss_summary = {{"vias_removed", kept ? gr.vias_removed : 0}, {"tracks_moved_layer", kept ? gr.tracks_moved_layer : 0},
                       {"segments_merged", kept ? gr.segments_merged : 0}, {"jogs_straightened", kept ? gr.jogs_straightened : 0},
                       {"tracks_centered", kept ? gr.tracks_centered : 0}, {"checks", gr.checks}, {"kept", kept}};
      if (kept) {
        res.tracks = std::move(gtracks);
        res.vias = std::move(gvias);
      }
    }
    if (job.power_vias && !net_current_map.empty()) {
      passes::PowerViaOptions pvo;
      pvo.via_current_a = job.via_current_a;
      pvo.soft_zones = opt.soft_zones;
      auto ptracks = res.tracks;
      auto pvias = res.vias;
      const auto pvr = passes::add_power_via_arrays(*route_board, rules, net_current_map, ptracks, pvias, pvo);
      bool kept = pvr.vias_added > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(ptracks, pvias, opt.soft_zones));
      log(fmt("power vias: %d sites checked, %d augmented, +%d vias (+%d stubs), %d sites short%s",
              pvr.sites_checked, pvr.sites_augmented, pvr.vias_added, pvr.stubs_added, pvr.sites_short,
              pvr.vias_added > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      power_via_summary = {{"sites_checked", pvr.sites_checked}, {"sites_augmented", kept ? pvr.sites_augmented : 0},
                           {"vias_added", kept ? pvr.vias_added : 0}, {"stubs_added", kept ? pvr.stubs_added : 0},
                           {"sites_short", pvr.sites_short}, {"kept", kept}};
      if (kept) {
        res.tracks = std::move(ptracks);
        res.vias = std::move(pvias);
      }
    }
    if (job.crosstalk_audit) {
      analysis::CrosstalkOptions xo;
      xo.max_parallel_length = mm_to_nm(job.crosstalk_max_mm);
      const auto cr = analysis::audit_crosstalk(*route_board, rules, res.tracks, xo);
      crosstalk_summary = analysis::crosstalk_json(*route_board, cr);
      log(fmt("crosstalk audit (3W, > %.2f mm): %zu finding%s across %d segment pairs",
              job.crosstalk_max_mm, cr.findings.size(), cr.findings.size() == 1 ? "" : "s", cr.pairs_checked));
      for (std::size_t fi = 0; fi < std::min<std::size_t>(cr.findings.size(), 5); ++fi) {
        const auto& f = cr.findings[fi];
        log(fmt("  3W violation: %s <-> %s on %s: %.2f mm parallel, min gap %.3f mm (< %.3f mm)",
                lb.board.nets[static_cast<std::size_t>(f.net_a)].name.c_str(),
                lb.board.nets[static_cast<std::size_t>(f.net_b)].name.c_str(),
                lb.board.copper_name(f.layer).c_str(),
                nm_to_mm(f.parallel_length), nm_to_mm(f.min_edge_gap), nm_to_mm(f.threshold_gap)));
      }
    }
    if (job.decap_vias) {
      passes::DecapViaOptions dvo;
      dvo.soft_zones = opt.soft_zones;
      auto dtracks = res.tracks;
      auto dvias = res.vias;
      const auto dvr = passes::add_decap_gnd_vias(*route_board, rules, dtracks, dvias, dvo);
      bool kept = dvr.vias_added > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(dtracks, dvias, opt.soft_zones));
      log(fmt("decap GND vias: %d decaps (%d already served), +%d vias (+%d stubs)%s",
              dvr.decaps_found, dvr.already_served, dvr.vias_added, dvr.stubs_added,
              dvr.vias_added > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      decap_via_summary = {{"decaps_found", dvr.decaps_found}, {"already_served", dvr.already_served},
                           {"vias_added", kept ? dvr.vias_added : 0}, {"stubs_added", kept ? dvr.stubs_added : 0}, {"kept", kept}};
      if (kept) {
        res.tracks = std::move(dtracks);
        res.vias = std::move(dvias);
      }
    }
    if (job.thermal_vias) {
      passes::ThermalViaOptions tvo;
      tvo.soft_zones = opt.soft_zones;
      auto tvias = res.vias;
      const auto tvr = passes::add_thermal_via_arrays(*route_board, rules, res.tracks, tvias, tvo);
      bool kept = tvr.vias_added > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(res.tracks, tvias, opt.soft_zones));
      log(fmt("thermal vias: %d thermal pads (%d augmented), +%d vias%s",
              tvr.pads_found, tvr.pads_augmented, tvr.vias_added,
              tvr.vias_added > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      thermal_via_summary = {{"pads_found", tvr.pads_found}, {"pads_augmented", kept ? tvr.pads_augmented : 0},
                             {"vias_added", kept ? tvr.vias_added : 0}, {"kept", kept}};
      if (kept) res.vias = std::move(tvias);
    }
    if (job.edge_via_fence) {
      passes::EdgeFenceOptions efo;
      efo.pitch = mm_to_nm(job.edge_fence_pitch_mm);
      efo.soft_zones = opt.soft_zones;
      auto evias = res.vias;
      const auto efr = passes::add_edge_via_fence(*route_board, rules, res.tracks, evias, efo);
      bool kept = efr.vias_added > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(res.tracks, evias, opt.soft_zones));
      log(fmt("edge via fence: %d sites tried, +%d GND vias (%d skipped DRC, %d keepout)%s",
              efr.sites_tried, efr.vias_added, efr.skipped_drc, efr.skipped_keepout,
              efr.vias_added > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      edge_fence_summary = {{"sites_tried", efr.sites_tried}, {"vias_added", kept ? efr.vias_added : 0},
                            {"skipped_drc", efr.skipped_drc}, {"skipped_keepout", efr.skipped_keepout}, {"kept", kept}};
      if (kept) res.vias = std::move(evias);
    }
    if (job.layout_audit) {
      model::Board ab = *route_board;
      ab.tracks.insert(ab.tracks.end(), res.tracks.begin(), res.tracks.end());
      ab.vias.insert(ab.vias.end(), res.vias.begin(), res.vias.end());
      analysis::LayoutAuditOptions lao;
      lao.net_currents = net_current_map;
      lao.via_current_a = job.via_current_a;
      const auto lar = analysis::audit_layout_rules(ab, rules, lao);
      layout_audit_summary = analysis::layout_audit_json(lar);
      log(fmt("layout audit (11 rules): %zu finding%s (VIPPO vias %d, test points %d/%d, thermal pads %d/%d)",
              lar.findings.size(), lar.findings.size() == 1 ? "" : "s", lar.vippo_count,
              lar.test_point_nets_covered, lar.test_point_nets_checked, lar.thermal_pads_with_vias, lar.thermal_pads_found));
      for (std::size_t fi = 0; fi < std::min<std::size_t>(lar.findings.size(), 10); ++fi) {
        const auto& f = lar.findings[fi];
        log(fmt("  rule #%d [%s] %s: %s", f.rule_number, f.severity.c_str(), f.target.c_str(), f.message.c_str()));
      }
    }
    if (job.widen_power) {
      if (opt.sink) opt.sink->publish(server::stage("widen", "begin", "power track widening"));
      passes::WidenOptions wo;
      wo.targets = widen_targets;
      wo.soft_zones = opt.soft_zones;
      wo.work_limit = job.pass_work;
      if (job.max_neck_mm > 0) wo.max_neck_length = mm_to_nm(job.max_neck_mm);
      // Coupled pairs keep their pair width.
      {
        const drc::RuleEngine re(lb.board, rules);
        auto pairs = opt.diff_pairs ? route::named_pairs(lb.board, re) : std::vector<std::pair<model::NetId, model::NetId>>{};
        pairs.insert(pairs.end(), opt.pair_nets.begin(), opt.pair_nets.end());
        for (const auto& [a, b2] : pairs) wo.skip_nets.push_back(a), wo.skip_nets.push_back(b2);
      }
      auto widened = res.tracks;
      const auto wr = passes::widen_tracks(*route_board, rules, widened, res.vias, wo);
      bool kept = wr.widened > 0;
      int before = -1, after = -1;
      if (kept) {
        const auto without = judge(res.tracks, res.vias, opt.soft_zones), with = judge(widened, res.vias, opt.soft_zones);
        before = without.at("");
        after = with.at("");
        kept = no_worse(without, with);
      }
      nlohmann::json nets = nlohmann::json::array();
      Coord total = 0;
      for (const auto& n : wr.nets) {
        auto widths = [&](const std::map<Coord, Coord>& m) {
          nlohmann::json j = nlohmann::json::object();
          for (const auto& [w, len] : m) j[mm(w)] = nm_to_mm(len);
          return j;
        };
        auto text = [&](const std::map<Coord, Coord>& m) {
          std::string t;
          for (const auto& [w, len] : m) t += (t.empty() ? "" : ", ") + fmt("%.2f mm at %s", nm_to_mm(len), mm(w).c_str());
          return t;
        };
        const std::string& net_name = lb.board.nets[static_cast<std::size_t>(n.net)].name;
        total += n.widened_length;
        nets.push_back({{"net", net_name}, {"target_mm", nm_to_mm(n.target)}, {"source", n.source}, {"tracks_below_target", n.tracks},
                        {"tracks_widened", n.widened}, {"tracks_at_target", n.at_target}, {"widened_mm", nm_to_mm(n.widened_length)},
                        {"before_mm_by_width", widths(n.before)}, {"after_mm_by_width", widths(kept ? n.after : n.before)}});
        if (n.widened > 0)
          log(fmt("  widen %s (target %s mm, %s): %d of %d tracks, %.2f mm; before %s; after %s", net_name.c_str(), mm(n.target).c_str(), n.source.c_str(),
                  n.widened, n.tracks, nm_to_mm(n.widened_length), text(n.before).c_str(), text(n.after).c_str()));
      }
      log(fmt("widen power: %d tracks of %zu nets widened, %.2f mm, %ld checks%s%s", wr.widened, wr.nets.size(), nm_to_mm(total), wr.checks,
              wr.out_of_work ? " (work budget used up)" : "",
              wr.widened > 0 && !kept ? fmt("; discarded: a net has more unconnected items with it (%d in all, %d without)", after, before).c_str() : ""));
      widen_summary = {{"tracks_widened", kept ? wr.widened : 0}, {"widened_mm", kept ? nm_to_mm(total) : 0.0}, {"checks", wr.checks},
                       {"out_of_work", wr.out_of_work}, {"kept", kept}, {"nets", nets}};
      if (job.max_neck_mm > 0) {
        nlohmann::json nv = nlohmann::json::array();
        for (const auto& v : wr.neck_violations) {
          const std::string& net_name = lb.board.nets[static_cast<std::size_t>(v.net)].name;
          log(fmt("  warning: neck-down max-length exceeded on %s: %.3f mm > %.3f mm (%d tracks)",
                  net_name.c_str(), nm_to_mm(v.necked_length), nm_to_mm(v.max_allowed), v.tracks));
          nv.push_back({{"net", net_name}, {"necked_mm", nm_to_mm(v.necked_length)},
                        {"max_allowed_mm", nm_to_mm(v.max_allowed)}, {"tracks", v.tracks}});
        }
        widen_summary["max_neck_mm"] = job.max_neck_mm;
        widen_summary["neck_splits"] = wr.neck_splits;
        widen_summary["neck_violations"] = std::move(nv);
      }
      if (kept) {
        res.tracks = std::move(widened);
        if (unconnected_after_refill >= 0) out.unconnected_after_refill = unconnected_after_refill = after;
      }
      if (opt.sink) opt.sink->publish(server::stage("widen", "end", fmt("%d tracks widened", kept ? wr.widened : 0)));
    }
    // Tuning profiles: each track of a single-ended profiled net narrowed to its profile's width on its layer (see above). Judged like the
    // other passes, though a narrower track keeps its ends, so it should never lose a connection.
    if (!tuning_widths.empty()) {
      auto narrowed = res.tracks;
      int n_narrowed = 0;
      std::map<std::string, int> by_class;
      for (auto& t : narrowed) {
        const auto it = tuning_widths.find(t.net);
        if (it == tuning_widths.end() || t.layer < 0 || static_cast<std::size_t>(t.layer) >= it->second.size()) continue;
        const Coord w = it->second[static_cast<std::size_t>(t.layer)];
        if (w > 0 && t.width > w) t.width = w, ++n_narrowed, ++by_class[rules.class_for(lb.board.nets[static_cast<std::size_t>(t.net)].name).name];
      }
      bool kept = n_narrowed > 0;
      if (kept) kept = no_worse(judge(res.tracks, res.vias, opt.soft_zones), judge(narrowed, res.vias, opt.soft_zones));
      log(fmt("tuning profiles: %d track%s narrowed to the profile's width on their layer%s", n_narrowed, n_narrowed == 1 ? "" : "s",
              n_narrowed > 0 && !kept ? "; discarded: a net has more unconnected items with it" : ""));
      for (auto& e : tuning_summary) e["tracks_narrowed"] = kept ? by_class[e["net_class"].get<std::string>()] : 0;
      if (kept) res.tracks = std::move(narrowed);
    }
    // --si-rules closes the audit loop (doc 18 B3, doc 05 §57): a layer change of a critical net that the reference-return audit finds with
    // the same reference net on both sides and no via of that net within the audit's radius asks for return-path stitching of that net
    // to that plane. A change between two different reference nets closes through a capacitor, which no pass places; it stays a warning.
    auto returns = stitch_returns;
    if (si_stitch) {
      model::Board routed = *route_board;
      routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
      routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
      analysis::ReturnPathOptions ro;
      for (const auto& c : critical) ro.name_patterns.push_back(lb.board.nets[static_cast<std::size_t>(c.net)].name);
      ro.refill_always = true;
      const Coord radius = static_cast<Coord>(ro.stitch_radius_mm * 1e6);
      for (const auto& n : analysis::analyse_return_paths(routed, rules, ro).nets) {
        si_missing_before += n.missing_stitches;
        for (const auto& ch : n.changes) {
          if (!ch.missing || ch.ref_from.empty() || ch.ref_from != ch.ref_to) continue;
          const model::NetId plane = lb.board.net_by_name(ch.ref_from);
          const bool seen = std::any_of(returns.begin(), returns.end(), [&](const auto& y) { return y.signal == n.net && y.plane == plane; });
          if (plane > 0 && plane != n.net && !seen) returns.push_back({n.net, plane, std::min(radius, static_cast<Coord>(crules::builtin_catalogue().stitch_via_within_mm * 1e6)), "si-rules"});
        }
      }
      log(fmt("si-rules: %d layer change%s of critical nets without a return stitch; %zu net%s to stitch to their plane", si_missing_before,
              si_missing_before == 1 ? "" : "s", returns.size() - stitch_returns.size(), returns.size() - stitch_returns.size() == 1 ? "" : "s"));
    }
    if (stitch_planes || stitch_islands || !returns.empty() || stitch_return) {
      if (opt.sink) opt.sink->publish(server::stage("stitch", "begin", "stitching vias"));
      passes::StitchOptions so;
      so.planes = stitch_planes;
      so.islands = stitch_islands;
      so.pitch = static_cast<Coord>((job.stitch_pitch_mm > 0 ? job.stitch_pitch_mm : crules::builtin_catalogue().stitch_via_within_mm) * 1e6);
      so.returns = returns;
      so.work_limit = job.pass_work;
      model::Board bd = *route_board;
      bd.tracks.insert(bd.tracks.end(), res.tracks.begin(), res.tracks.end());
      bd.vias.insert(bd.vias.end(), res.vias.begin(), res.vias.end());
      const auto sr = passes::stitch_vias(bd, rules, so);
      for (const auto& w : sr.warnings) log("warning: " + w);
      bool kept = !sr.vias.empty();
      int before = -1, after = -1;
      if (kept) {
        auto with = res.vias;
        with.insert(with.end(), sr.vias.begin(), sr.vias.end());
        const auto without = judge(res.tracks, res.vias, true), with_vias = judge(res.tracks, with, true);
        before = without.at("");
        after = with_vias.at("");
        kept = no_worse(without, with_vias) && lengths_no_worse(res.tracks, res.vias, res.tracks, with);
      }
      std::map<model::NetId, std::pair<int, int>> per_net;  // net -> (grid vias, return-path vias)
      for (std::size_t i = 0; i < sr.vias.size() && kept; ++i) ++(sr.return_path[i] ? per_net[sr.vias[i].net].second : per_net[sr.vias[i].net].first);
      nlohmann::json nets = nlohmann::json::array(), rets = nlohmann::json::array();
      int grid = 0, ret = 0;
      for (const auto& [n, c] : per_net) {
        const std::string& net_name = lb.board.nets[static_cast<std::size_t>(n)].name;
        nets.push_back({{"net", net_name}, {"plane", c.first}, {"return_path", c.second}});
        log(fmt("  stitch %s: %d plane vias, %d return-path vias", net_name.c_str(), c.first, c.second));
        grid += c.first;
        ret += c.second;
      }
      for (const auto& r : sr.returns) {
        const std::string& sig = lb.board.nets[static_cast<std::size_t>(r.signal)].name;
        const std::string& pl = lb.board.nets[static_cast<std::size_t>(r.plane)].name;
        const int now = kept ? r.stitched_after : r.stitched_before;
        rets.push_back({{"net", sig}, {"plane_net", pl}, {"source", r.source}, {"distance_mm", nm_to_mm(r.distance)}, {"signal_vias", r.signal_vias},
                        {"stitched_before", r.stitched_before}, {"stitched_after", now}, {"unstitched_before", r.signal_vias - r.stitched_before},
                        {"unstitched_after", r.signal_vias - now}});
        log(fmt("  return path %s over %s (%s, within %s mm): %d vias, %d stitched before, %d after", sig.c_str(), pl.c_str(), r.source.c_str(),
                mm(r.distance).c_str(), r.signal_vias, r.stitched_before, now));
      }
      if (stitch_return && sr.returns.empty()) log("  stitching: no net needs a reference plane (component rules of kind reference_plane, or --stitch-return)");
      log(fmt("stitch vias: %d plane, %d return-path; %d grid sites in overlapping fills (%d already tied, %d blocked), %d dropped after the refill, "
              "%ld checks%s%s",
              grid, ret, sr.sites, sr.site_served, sr.site_blocked, sr.dropped, sr.checks, sr.out_of_work ? " (work budget used up)" : "",
              sr.discarded ? "; withdrawn: the refill with the vias cut a fill"
              : !sr.vias.empty() && !kept ? fmt("; discarded: a net has more unconnected items with them (%d in all, %d without)", after, before).c_str() : ""));
      if (stitch_islands)
        log(fmt("stitch islands: %d fill pieces with a pad cut off from their net, %d tied by a via (%d without a site; %d sites tried: "
                "%d too close to a new via, %d by text, %d by the via check, %d by other fills)",
                sr.islands, sr.island_vias, sr.island_no_site, sr.island_sites, sr.island_rejected[0], sr.island_rejected[1],
                sr.island_rejected[2], sr.island_rejected[3]));
      stitch_summary = {{"plane_vias", grid}, {"return_path_vias", ret}, {"islands", sr.islands}, {"island_vias", sr.island_vias}, {"sites", sr.sites}, {"sites_already_tied", sr.site_served},
                        {"sites_blocked", sr.site_blocked}, {"dropped", sr.dropped}, {"checks", sr.checks}, {"out_of_work", sr.out_of_work},
                        {"kept", kept}, {"pitch_mm", nm_to_mm(so.pitch)}, {"nets", nets}, {"return_paths", rets}};
      if (kept) {
        for (std::size_t i = 0; i < sr.vias.size(); ++i) {
          // Ids above the router's own, so the viewer shows the vias without replacing anything.
          if (opt.sink) opt.sink->publish(server::via_add(static_cast<server::ObjectId>(1'000'000'000 + i), sr.vias[i]));
          res.vias.push_back(sr.vias[i]);
        }
        if (unconnected_after_refill >= 0) out.unconnected_after_refill = unconnected_after_refill = after;
      }
      if (opt.sink) opt.sink->publish(server::stage("stitch", "end", fmt("%d vias added", grid + ret)));
    }
    for (auto& e : judge_cache)
      if (e.has_board && e.matches(res.tracks, res.vias, true) && !refill_cache.matches(route_board, res.tracks, res.vias)) {
        refill_cache.store(route_board, res.tracks, res.vias, e.board, e.zones);
        break;
      }
  }
  nlohmann::json pour_summary;
  std::vector<std::pair<std::size_t, std::vector<std::pair<int, std::vector<geom::Point>>>>> refilled_saved;
  if (!pours.empty() || !saved_filled.empty()) {
    // Refill generated pours and saved-fill zones routed softly (issue #98) for the final copper before writing.
    const model::Board* filled_board = nullptr;
    drc::RefillResult filled;
    if (refill_cache.matches(&lb.board, res.tracks, res.vias)) {
      filled_board = &refill_cache.board;
    } else {
      model::Board routed = lb.board;
      routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
      routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
      filled = drc::refill_zones(routed, rules);
      refill_cache.store(&lb.board, res.tracks, res.vias, filled.board, filled.zones);
      filled_board = &filled.board;
    }
    if (!pours.empty()) {
      pour_summary = nlohmann::json::array();
      for (auto& [i, p] : pours) {
        p.zone.fills = filled_board->zones[i].fills;
        double area = 0;
        for (const auto& [l, ring] : p.zone.fills) area += std::abs(geom::area(ring));
        const int layer = std::countr_zero(p.zone.copper);
        log(fmt("pour %s on %s: %zu filled polygons, %.0f mm2 after routing", lb.board.nets[static_cast<std::size_t>(p.zone.net)].name.c_str(),
                lb.board.copper_name(layer).c_str(), p.zone.fills.size(), area / 1e12));
        pour_summary.push_back({{"net", lb.board.nets[static_cast<std::size_t>(p.zone.net)].name}, {"layer", lb.board.copper_name(layer)},
                                {"reason", p.reason}, {"clearance_mm", nm_to_mm(p.zone.clearance)}, {"polygons", p.zone.fills.size()},
                                {"area_mm2", std::round(area / 1e10) / 100.0}});
      }
    }
    for (const std::size_t i : saved_filled) refilled_saved.emplace_back(i, filled_board->zones[i].fills);
  }
  if (!job.out.empty()) {
    live::field("stage", "writing the board");
    io::BoardEditor ed(lb, opt.seed);
    for (const auto& [pi, net] : pin_swap_res.pad_updates) ed.set_pad_net(static_cast<std::size_t>(pi), net);
    for (const auto& t : res.tracks) ed.add_track(t);
    for (const auto& v : res.vias) ed.add_via(v);
    for (const auto& [i, p] : pours) ed.set_zone_fills(i, p.zone.fills);
    for (const auto& [i, fills] : refilled_saved) ed.set_zone_fills(i, fills);
    ed.save(job.out);
    copy_project_files(job.in, job.out);
  }
  // Reference-return audit (issue #7, doc 05 §42): the selected nets on the board as routed, fills redone for the new copper.
  nlohmann::json return_path_summary;
  {
    const auto& rp = job.return_paths;
    if (!rp.name_patterns.empty() || !rp.net_classes.empty() || rp.diff_pairs) {
      auto ro = rp;
      ro.refill_always = true;  // the fills in the file predate the new vias and tracks
      if (ro.diff_pairs) {
        const drc::RuleEngine re(*route_board, rules);
        ro.pair_nets = route::named_pairs(*route_board, re);
      }
      model::Board routed = *route_board;
      routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
      routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
      if (refill_cache.matches(route_board, res.tracks, res.vias)) {
        ro.pre_refilled = &refill_cache.board;
        ro.pre_refilled_zones = refill_cache.zones;
      }
      const auto rpr = analysis::analyse_return_paths(routed, rules, ro);
      log(fmt("return paths: %zu net%s analysed", rpr.nets.size(), rpr.nets.size() == 1 ? "" : "s"));
      for (const auto& l : analysis::return_path_lines(routed, rpr)) log("  " + l);
      return_path_summary = analysis::return_path_json(routed, rpr);
      if (opt.sink)
        for (const auto& n : rpr.nets) opt.sink->publish(analysis::return_path_message(routed, n));
    }
  }
  // Critical nets after the route (issue #24): vias, length and the plane crossings of each, so the three rules can be judged on the board they produced.
  nlohmann::json critical_summary;
  if (!critical.empty() || critical_audit_only) {  // audit only with none found: the report says the board was looked at
    std::map<model::NetId, int> vias_by_net;
    std::map<model::NetId, double> length_by_net;
    for (const auto& v : res.vias) ++vias_by_net[v.net];
    for (const auto& t : res.tracks) length_by_net[t.net] += std::hypot(static_cast<double>(t.a.x - t.b.x), static_cast<double>(t.a.y - t.b.y)) / 1e6;
    std::map<std::string, analysis::NetReturn> audit;
    std::vector<std::string> audit_messages;  // each critical net's return path for the viewer's overlay
    bool has_zones = false;
    for (const auto& z : route_board->zones) has_zones = has_zones || (!z.rule_area && z.net > 0);
    if (has_zones && route_board->copper_count() > 1) {
      analysis::ReturnPathOptions ro;
      for (const auto& c : critical) ro.name_patterns.push_back(lb.board.nets[static_cast<std::size_t>(c.net)].name);
      ro.refill_always = true;  // the fills in the file predate the new vias and tracks
      model::Board routed = *route_board;
      routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
      routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
      if (refill_cache.matches(route_board, res.tracks, res.vias)) {
        ro.pre_refilled = &refill_cache.board;
        ro.pre_refilled_zones = refill_cache.zones;
      }
      for (auto& n : analysis::analyse_return_paths(routed, rules, ro).nets) {
        audit_messages.push_back(analysis::return_path_message(routed, n));
        audit[n.name] = std::move(n);
      }
    }
    critical_summary = nlohmann::json::object();
    critical_summary["mode"] = critical_audit_only ? "audit" : "route";  // audit: found and audited by default, the route did not treat them apart
    critical_summary["options"] = {{"first", opt.critical_first}, {"via_mult", opt.critical_via_mult}, {"split_cost", opt.split_cost}, {"split_hard", opt.split_hard},
                                   {"via_max", job.critical_via_max}};
    critical_summary["nets"] = nlohmann::json::array();
    int total_vias = 0, total_crossings = 0, over_limit = 0, total_missing = 0;
    const double ro_radius_mm = analysis::ReturnPathOptions{}.stitch_radius_mm, ro_warn_detour_mm = analysis::ReturnPathOptions{}.warn_detour_mm;
    critical_summary["detour_listed_over_mm"] = ro_warn_detour_mm;  // the warnings name each void whose detour is longer
    for (const auto& c : critical) {
      const std::string& net_name = lb.board.nets[static_cast<std::size_t>(c.net)].name;
      const int vias = vias_by_net.count(c.net) ? vias_by_net[c.net] : 0;
      nlohmann::json row{{"name", net_name}, {"tier", c.tier}, {"why", c.why}, {"vias", vias}, {"length_mm", std::round((length_by_net.count(c.net) ? length_by_net[c.net] : 0.0) * 1000) / 1000}};
      std::vector<std::string> warn;
      int unrouted = 0;  // failures are written "NET: A -> B (...)"
      for (const auto& f : res.failures)
        if (f.rfind(net_name + ": ", 0) == 0) ++unrouted;
      row["unrouted"] = unrouted;
      if (unrouted > 0) warn.push_back(fmt("%d connection%s not routed", unrouted, unrouted == 1 ? "" : "s"));
      if (job.critical_via_max > 0 && vias > job.critical_via_max) {
        warn.push_back(fmt("%d vias, over the limit of %d", vias, job.critical_via_max));
        ++over_limit;
      }
      if (const auto it = audit.find(net_name); it != audit.end()) {
        const auto& n = it->second;
        row["void_crossings"] = n.void_count;
        row["detour_mm"] = std::round(n.detour_mm * 1000) / 1000;
        row["splits"] = n.split_count;
        row["uncovered_mm"] = std::round(n.uncovered_mm * 1000) / 1000;
        row["missing_stitches"] = n.missing_stitches;
        total_crossings += n.void_count;
        total_missing += n.missing_stitches;
        if (n.split_count > 0) warn.push_back(fmt("crosses %d split%s of its reference plane", n.split_count, n.split_count == 1 ? "" : "s"));
        else if (n.void_count > 0) warn.push_back(fmt("runs over %d void%s of its reference plane (detour %.2f mm)", n.void_count, n.void_count == 1 ? "" : "s", n.detour_mm));
        // Where (doc 18 B3): each layer change without a return closure and each void whose detour is over the audit's threshold, with its place.
        int listed = 0, more = 0;
        auto place = [&](const std::string& w) { (++listed <= 8 ? warn.push_back(w) : void(++more)); };
        for (const auto& ch : n.changes)
          if (ch.missing)
            place(fmt("layer change %s to %s at (%.3f, %.3f) mm: %s", lb.board.copper_name(ch.from_layer).c_str(), lb.board.copper_name(ch.to_layer).c_str(),
                      nm_to_mm(ch.at.x), nm_to_mm(ch.at.y),
                      ch.ref_from.empty() || ch.ref_to.empty() ? "no reference copper on one side"
                      : ch.ref_from == ch.ref_to ? fmt("no via of %s within %.1f mm", ch.ref_from.c_str(), ro_radius_mm).c_str()
                                                 : fmt("references %s and %s, no capacitor between them within %.1f mm", ch.ref_from.c_str(), ch.ref_to.c_str(), ro_radius_mm).c_str()));
        for (const auto& v : n.voids)
          if (!v.no_path && v.detour_mm > ro_warn_detour_mm)
            place(fmt("detour of %.2f mm round a void on %s at (%.3f, %.3f) mm", v.detour_mm, lb.board.copper_name(v.layer).c_str(), nm_to_mm(v.entry.x), nm_to_mm(v.entry.y)));
        if (more > 0) warn.push_back(fmt("and %d more place%s", more, more == 1 ? "" : "s"));
      }
      row["warnings"] = warn;
      total_vias += vias;
      critical_summary["nets"].push_back(row);
    }
    critical_summary["totals"] = {{"nets", critical.size()}, {"vias", total_vias}, {"void_crossings", total_crossings}, {"over_via_limit", over_limit}};
    if (!audit.empty()) critical_summary["totals"]["missing_stitches"] = total_missing;
    if (si_stitch) critical_summary["totals"]["missing_stitches_before_stitching"] = si_missing_before;
    log(fmt("critical nets after the route: %zu nets, %d vias, %d plane void crossings%s%s", critical.size(), total_vias, total_crossings,
            audit.empty() ? " (no reference plane on the board: crossings not measured)" : fmt(", %d layer changes without a return stitch", total_missing).c_str(),
            si_stitch ? fmt(" (%d before the stitching pass)", si_missing_before).c_str() : ""));
    for (const auto& row : critical_summary["nets"])
      for (const auto& w : row["warnings"]) log("  " + row["name"].get<std::string>() + ": " + w.get<std::string>());
    if (opt.sink) {
      for (const auto& m : audit_messages) opt.sink->publish(m);
      opt.sink->publish(nlohmann::json{{"type", "critical_nets"}, {"nets", critical_summary["nets"]}, {"totals", critical_summary["totals"]}}.dump());
    }
  }
  // The whole job, every variant included: a portfolio on fewer threads than variants runs them one after
  // another, so the winner's own time understates the run several times over (by more than the variant count
  // when the winner is one of the quicker variants).
  const double job_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_job).count();
  log(fmt("routed %d/%d connections, %zu tracks, %zu vias, pitch %.3f mm, %ld expansions, %.2f s (best variant %.2f s)", res.routed,
          res.connections, res.tracks.size(), res.vias.size(), nm_to_mm(res.pitch), res.expansions, job_seconds, res.seconds));
  for (const auto& f : res.failures) log("  unrouted: " + f);
  live::field("result", fmt("%d of %d routed, %zu tracks, %zu vias", res.routed, res.connections, res.tracks.size(), res.vias.size()));
  // Why each open connection is open (doc 20 §2.4): a pin that the board's fixed copper walls in, on every layer and with no via
  // beside it, cannot be connected by any router as placed. The proof is a flood fill of the space a track of the net's width
  // has (route/../analysis/escape_proof.hpp); a pin that is not walled in is open through congestion.
  nlohmann::json why_open;
  std::unique_ptr<analysis::EscapeAnalyser> why_ea;
  std::unordered_map<int, bool> why_enclosed_cache;
  if (job.why_open && res.routed < res.connections) {
    live::field("stage", "why open: proving the open pins");
    const auto t_why = std::chrono::steady_clock::now();
    analysis::EscapeOptions eo;
    eo.soft = opt.soft_zones;
    eo.via_in_pad = opt.via_in_pad;
    why_ea = std::make_unique<analysis::EscapeAnalyser>(lb.board, rules, eo);
    const analysis::EscapeAnalyser& ea = *why_ea;
    std::vector<int> pads;
    for (const auto& u : res.unrouted)
      for (const int p : {u.pad_a, u.pad_b})
        if (p >= 0) pads.push_back(p);
    std::sort(pads.begin(), pads.end());
    pads.erase(std::unique(pads.begin(), pads.end()), pads.end());
    if (pads.size() > 400) pads.resize(400);
    nlohmann::json proved = nlohmann::json::array(), neck_pins = nlohmann::json::array();
    int congested = 0, neck = 0, vip = 0, soft_only = 0;
    bool want_soft_zones = false, want_soft_graphics = false;
    std::vector<analysis::PinEscape> results(pads.size());
    const int n_why = std::min<int>(std::max(1, job.threads), static_cast<int>(pads.size()));
    if (n_why > 1) {
      std::atomic<std::size_t> next_pin{0};
      std::vector<std::thread> workers;
      workers.reserve(static_cast<std::size_t>(n_why));
      for (int t = 0; t < n_why; ++t)
        workers.emplace_back([&] {
          for (std::size_t k; (k = next_pin.fetch_add(1, std::memory_order_relaxed)) < pads.size();) results[k] = ea.run(pads[k]);
        });
      for (auto& th : workers) th.join();
    } else {
      for (std::size_t k = 0; k < pads.size(); ++k) results[k] = ea.run(pads[k]);
    }
    for (std::size_t k = 0; k < pads.size(); ++k) {
      const int p = pads[k];
      const auto& e = results[k];
      why_enclosed_cache[p] = e.analysed && e.enclosed;
      if (!e.analysed) continue;
      if (e.soft_only) {
        ++soft_only;
        want_soft_zones |= e.text.find("--soft-zones") != std::string::npos;
        want_soft_graphics |= e.text.find("--soft-copper-graphics") != std::string::npos;
        log("  open by the router's settings: " + e.text);
        continue;
      }
      if (!e.enclosed && (e.neck_width > 0 || e.small_via_fits)) {
        ++neck;
        log("  needs a narrower track or via: " + e.text);
        // What would help, pin by pin: the widest track that gets out, or the smaller via that fits beside it.
        nlohmann::json np{{"pin", analysis::pad_label(lb.board, p)}, {"net", lb.board.nets[static_cast<std::size_t>(lb.board.pads[static_cast<std::size_t>(p)].net)].name},
                          {"width_mm", nm_to_mm(e.width)}, {"small_via_fits", e.small_via_fits}, {"text", e.text}};
        if (e.neck_width > 0) np["neck_width_mm"] = nm_to_mm(e.neck_width);
        neck_pins.push_back(std::move(np));
        continue;
      }
      if (!e.enclosed) {
        ++congested;
        continue;
      }
      vip += e.via_in_pad_fits;
      log("  cannot connect: " + e.text);
      nlohmann::json walls = nlohmann::json::array();
      for (const auto& w : e.walls) walls.push_back(w);
      proved.push_back({{"pin", analysis::pad_label(lb.board, p)}, {"net", lb.board.nets[static_cast<std::size_t>(lb.board.pads[static_cast<std::size_t>(p)].net)].name},
                        {"width_mm", nm_to_mm(e.width)}, {"via_in_pad_fits", e.via_in_pad_fits}, {"walls", walls},
                        {"text", e.text}});
    }
    const double why_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_why).count();
    log(fmt("why open: %zu pins of open connections; %zu walled in by fixed copper (%d of them with a via in the pad), %d only for the class's track or via, %d only by "
            "zone fills or copper graphics, %d open through congestion (%.2f s)",
            pads.size(), proved.size(), vip, neck, soft_only, congested, why_s));
    // What to try next, by why the pins are open (doc 20 §2.5): the design changes (a part moved, a rule, more layers) are offered,
    // never made silently.
    nlohmann::json next = nlohmann::json::array();
    if (!proved.empty())
      next.push_back(fmt("move a part or change the rules around the %zu pin%s walled in above: no router can connect them as placed", proved.size(),
                         proved.size() == 1 ? "" : "s"));
    if (want_soft_zones || want_soft_graphics)
      next.push_back(fmt("route again with%s%s: %d pin%s walled in only by %s", want_soft_zones ? " --soft-zones" : "", want_soft_graphics ? " --soft-copper-graphics" : "",
                         soft_only, soft_only == 1 ? " is" : "s are", want_soft_zones && want_soft_graphics ? "zone fills and copper graphics" : want_soft_zones ? "zone fills" : "copper graphics"));
    if (neck > 0)
      next.push_back(fmt("%d pin%s out only with a track or via smaller than the net class's (the board's minimums allow them; see each pin's text): "
                         "check that the net is not in --no-neck-nets, or lower the class's track width or via size", neck, neck == 1 ? " gets" : "s get"));
    if (congested > 0)
      next.push_back(fmt("%d pin%s open through congestion: more search (%s--work, --variants) or more copper layers (--try-layers 2,4 routes each count "
                         "and compares them)", congested, congested == 1 ? " is" : "s are", job.rescue || opt.relax ? "" : "the relax rescue without --no-rescue, "));
    // M26 F9: on two layers, connections whose straight lines cross this often (per connection) were never routed clean on srj20;
    // calibration in bench/records/m26/f9.
    if (congested > 0 && lb.board.copper_count() == 2 && res.connections > 0 &&
        static_cast<double>(res.line_crossings) / res.connections >= kTwoLayerCrossings)
      next.push_back(fmt("the connections' straight lines cross %.1f times each (%ld crossings for %d connections): two-layer boards this crossed were "
                         "not routed clean in testing; consider a third or fourth layer (--try-layers 2,4)",
                         static_cast<double>(res.line_crossings) / res.connections, res.line_crossings, res.connections));
    for (const auto& n : next) log("  next: " + n.get<std::string>());
    why_open = {{"pins", pads.size()}, {"walled_in", proved.size()}, {"soft_only", soft_only}, {"congested", congested}, {"neck_down", neck},
                {"via_in_pad", vip}, {"proved", proved}, {"neck_pins", neck_pins}, {"next", next}, {"seconds", why_s}};
  }
  live::field("stage", "summary and reports");
  {
    const auto t = all_work.total();
    log(fmt("work (all variants): %ld expansions, %ld flood cells, %ld cell checks, %ld fixed-copper checks, %ld field cells in %ld fields, "
            "%ld commits, %ld rips",
            t.expansions, t.flood_cells, t.cell_checks, t.fixed_checks, t.field_cells, t.fields, t.commits, t.rips));
  }
  for (std::size_t r = 0; r < res.escape_rings.size(); ++r)
    log(fmt("  deep-array ring %zu: %d of %d pins connected", r + 1, res.escape_rings[r].second, res.escape_rings[r].first));
  if (res.global_stats.ran) {
    const auto& gs = res.global_stats;
    log(fmt("  global plan: %d x %d x %d tiles (%.2f mm), %d overflow edges, %d overflow via tiles (setup %.3f s, route %.3f s)",
            gs.tiles_x, gs.tiles_y, gs.layers, nm_to_mm(gs.tile), gs.overflow_edges, gs.overflow_via_tiles, gs.seconds_capacity,
            gs.seconds_route));
  }
  if (opt.cut_report) {
    auto line = [&](const route::CutLine& c) {
      return fmt("%s = %.2f mm: %d nets must cross, %d tracks fit", c.vertical ? "x" : "y", nm_to_mm(c.at), c.demand, c.capacity);
    };
    if (res.tightest_cut.demand > 0) log("  tightest cut line " + line(res.tightest_cut));
    for (const auto& c : res.over_cuts) log("  cut proof: unroutable across " + line(c));
  }
  out.items = items_json(lb.board, res);
  if (!removed_items.is_null()) out.items["removed"] = removed_items;  // the input's copper that the repair lifted (doc 05 §75)
  if (!job.items_out.empty()) std::ofstream(job.items_out) << out.items.dump();
  out.summary = {{"routed", res.routed},     {"connections", res.connections}, {"tracks", res.tracks.size()},
                 {"vias", res.vias.size()},  {"seconds", job_seconds},         {"variant_seconds", res.seconds},
                 {"expansions", res.expansions}, {"pitch_mm", nm_to_mm(res.pitch)}, {"failures", res.failures},
                 {"variant", best_index}, {"variant_name", best_name}, {"escape_corridors", res.escape_corridors},
                 {"escape_corridor_mm", res.escape_corridor_mm}, {"package_pin_edges", res.package_pin_edges}, {"line_crossings", res.line_crossings}, {"escape_reclaimed", res.escape_reclaimed},
                 {"bundle_groups", res.bundle_groups}, {"bundle_spines", res.bundle_spines}, {"bundle_conns", res.bundle_conns}, {"bundle_lanes", res.bundle_lanes}, {"tunnels", res.tunnels}};
  if (!variant_rows.empty()) out.summary["variants"] = std::move(variant_rows);
  // M22 repair steps (D156), only when they ran: a run without them writes the summary it always did.
  for (const auto& [k, v] : {std::pair<const char*, long>{"via_shoves", res.via_shoves}, {"via_shove_trials", res.via_shove_trials}, {"window_escalations", res.window_escalations},
                             {"via_retried", res.via_retried}, {"fanout_holds", res.fanout_holds}, {"fanout_heads", res.fanout_heads}})
    if (v > 0) out.summary[k] = v;
  if (!refill_summary.is_null()) {
    out.summary["refill"] = refill_summary;
    out.summary["unconnected_after_refill"] = unconnected_after_refill;
  }
  if (!return_path_summary.is_null()) out.summary["return_paths"] = return_path_summary;
  if (!critical_summary.is_null()) out.summary["critical_nets"] = critical_summary;
  if (!tuning_summary.is_null()) out.summary["tuning_profiles"] = tuning_summary;
  if (!footprint_summary.is_null()) out.summary["footprint_check"] = footprint_summary;
  if (!advice_summary.is_null()) out.summary["advice"] = advice_summary;
  if (!rescue_summary.is_null()) out.summary["rescue"] = rescue_summary;
  if (!repair_summary.is_null()) out.summary["repair"] = repair_summary;
  if (islands_cut > 0) out.summary["islands_cut"] = islands_cut;
  if (!why_open.is_null()) out.summary["why_open"] = why_open;
  if (!fit_summary.is_null()) out.summary["fitted_rules"] = fit_summary;
  if (!cr_classes.empty()) out.summary["component_rule_net_classes"] = cr_classes;
  if (!widen_summary.is_null()) out.summary["widen"] = widen_summary;
  if (!pin_swap_summary.is_null()) out.summary["pin_swaps"] = pin_swap_summary;
  if (!opt.route_guides.empty()) {
    nlohmann::json rgs = nlohmann::json::array();
    for (const auto& rg : opt.route_guides)
      rgs.push_back({{"name", rg.name}, {"source", rg.source}, {"nets", rg.nets.size()},
                     {"hard", rg.hard}, {"radius_mm", nm_to_mm(rg.radius)}});
    out.summary["route_guides"] = {{"corridors", std::move(rgs)}, {"connections_matched", res.route_guides_matched}};
  }
  if (!detected_xsignals.empty() || !opt.xsignal_groups.empty()) {
    nlohmann::json xs_groups = nlohmann::json::array();
    if (!opt.xsignal_groups.empty()) {
      model::Board routed = *route_board;
      routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
      routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
      const auto joined = route::nets_joined(routed, rules);
      const auto vh = drc::via_heights(routed, rules);
      for (const auto& xg : opt.xsignal_groups) {
        const auto st = route::measure_xsignal_group(routed, vh, routed.tracks, routed.arcs, routed.vias, joined, xg);
        nlohmann::json mems = nlohmann::json::array();
        for (const auto& m : st.members)
          mems.push_back({{"name", m.name}, {"routed", m.routed}, {"total_mm", m.total_length / 1e6},
                          {"track_mm", m.track_length / 1e6}, {"via_mm", m.via_length / 1e6},
                          {"passive_mm", m.passive_length / 1e6}, {"vias", m.vias}, {"hops", m.passives.size()}});
        xs_groups.push_back({{"name", st.name}, {"routed", st.routed}, {"skew_mm", st.skew() / 1e6},
                             {"skew_limit_mm", nm_to_mm(st.skew_limit)}, {"within_limit", st.within_limit()},
                             {"members", std::move(mems)}});
      }
    }
    out.summary["xsignals"] = {{"detected", detected_xsignals.size()}, {"groups_tuned", res.xsignals_tuned},
                               {"groups", std::move(xs_groups)}};
  }
  if (!octilinear_summary.is_null()) out.summary["octilinear"] = octilinear_summary;
  if (!gloss_summary.is_null()) out.summary["gloss"] = gloss_summary;
  if (!power_via_summary.is_null()) out.summary["power_vias"] = power_via_summary;
  if (!crosstalk_summary.is_null()) out.summary["crosstalk"] = crosstalk_summary;
  if (!decap_via_summary.is_null()) out.summary["decap_vias"] = decap_via_summary;
  if (!thermal_via_summary.is_null()) out.summary["thermal_vias"] = thermal_via_summary;
  if (!edge_fence_summary.is_null()) out.summary["edge_via_fence"] = edge_fence_summary;
  if (!layout_audit_summary.is_null()) out.summary["layout_audit"] = layout_audit_summary;
  if (!stitch_summary.is_null()) out.summary["stitch"] = stitch_summary;
  if (!rf_summary.is_null()) out.summary["rf_nets"] = rf_summary;
  if (!lanes_summary.is_null()) out.summary["thermal_lanes"] = lanes_summary;
  if (!pour_summary.is_null()) out.summary["pours"] = pour_summary;
  out.summary["copper_layers"] = lb.board.copper_count();
  // Style metric of the new copper (doc 05 §39.2): measured only, never fed back into routing.
  out.summary["style"] = passes::style_json(lb.board, passes::measure_style(lb.board, res.tracks, {}, res.vias));
  out.summary["work"] = work_json(res.work);
  out.summary["work_all_variants"] = work_json(all_work);
  // Differential pairs (doc 05 §15): how each wanted pair came out, measured on the new copper (only when pairs are on).
  if (opt.diff_pairs || !opt.pair_nets.empty()) {
    const drc::RuleEngine re(lb.board, rules);
    auto want = opt.diff_pairs ? route::named_pairs(lb.board, re) : std::vector<std::pair<model::NetId, model::NetId>>{};
    for (const auto& p : opt.pair_nets)
      if (std::find(want.begin(), want.end(), p) == want.end() && std::find(want.begin(), want.end(), std::make_pair(p.second, p.first)) == want.end())
        want.push_back(p);
    nlohmann::json pj = nlohmann::json::array();
    log(fmt("differential pairs: %zu wanted, %d coupled pair routes (re-coupling included), %ld work units", want.size(), res.pairs, res.pair_work) +
        (res.pairs_over_share > 0 ? fmt(", %d attempts left to single routing (--pair-share)", res.pairs_over_share) : std::string()));
    if (res.pair_retried > 0) log(fmt("  %d of them coupled by the wider retry (--pair-retry-leg-mm)", res.pair_retried));
    out.summary["pair_work"] = res.pair_work;
    for (const auto& [na, nb] : want) {
      const auto pr = route::pair_rule(lb.board, rules, re, na, nb);
      const auto st = route::measure_pair(res.tracks, res.vias, na, nb, route::coupled_threshold(pr));
      const std::string& a = lb.board.nets[static_cast<std::size_t>(na)].name;
      const std::string& b = lb.board.nets[static_cast<std::size_t>(nb)].name;
      log(fmt("  %s / %s: %.1f mm, coupled %.0f %%, gap %.3f mm (target %.3f, %s), skew %.3f mm, vias %d/%d", a.c_str(), b.c_str(),
              (st.length_a + st.length_b) / 2e6, 100 * st.coupled_share(), st.gap_median / 1e6, nm_to_mm(pr.gap), pr.source.c_str(), st.skew() / 1e6,
              st.vias_a, st.vias_b));
      pj.push_back({{"net_a", a}, {"net_b", b}, {"coupled_share", st.coupled_share()}, {"gap_mm", st.gap_median / 1e6}, {"target_gap_mm", nm_to_mm(pr.gap)},
                    {"skew_mm", st.skew() / 1e6}, {"length_mm", (st.length_a + st.length_b) / 2e6}});
    }
    out.summary["pairs"] = pj;
  }
  // Buses: every group measured on the board as written (existing copper and the new), not on the router's own
  // book-keeping; `tracemaker buses` gives the same numbers for the output file.
  if (!bus_groups.empty()) {
    model::Board routed = lb.board;
    routed.tracks.insert(routed.tracks.end(), res.tracks.begin(), res.tracks.end());
    routed.vias.insert(routed.vias.end(), res.vias.begin(), res.vias.end());
    const auto joined = route::nets_joined(routed, rules);
    nlohmann::json bj = nlohmann::json::array();
    log(fmt("buses: %d connections routed as lanes, %d left their bus", res.bus_lanes, res.bus_left));
    for (const auto& g : bus_groups) {
      std::string line;
      bj.push_back(bus_report(routed, rules, joined, g, &line));
      log("  " + line);
    }
    out.summary["buses"] = bj;
    out.summary["bus_lanes"] = res.bus_lanes;
    out.summary["bus_left"] = res.bus_left;
  }
  if (res.global_stats.ran) {
    const auto& gs = res.global_stats;
    std::string mode = "cut-report";
    if (opt.global_route && opt.global_confine && opt.global_strict_corridor_only) mode = "global-corridor-only";
    else if (opt.global_route && opt.global_confine) mode = "global-confine";
    else if (opt.global_route && opt.global_congestion) mode = "global+congestion";
    else if (opt.global_route) mode = "global";
    else if (opt.global_congestion) mode = "global-congestion";
    out.summary["global_plan"] = {
        {"mode", mode},
        {"tiles_x", gs.tiles_x},
        {"tiles_y", gs.tiles_y},
        {"layers", gs.layers},
        {"tile_mm", nm_to_mm(gs.tile)},
        {"overflow_edges", gs.overflow_edges},
        {"total_overflow", gs.total_overflow},
        {"overflow_via_tiles", gs.overflow_via_tiles},
        {"seconds_capacity", gs.seconds_capacity},
        {"seconds_route", gs.seconds_route},
        {"util_eighths",
         {{"lt4", gs.util_hist[0]},
          {"4_5", gs.util_hist[1]},
          {"6_7", gs.util_hist[2]},
          {"8_11", gs.util_hist[3]},
          {"ge12", gs.util_hist[4]}}},
    };
  }
  if (opt.cut_report) {
    auto cj = [](const route::CutLine& c) {
      return nlohmann::json{{"axis", c.vertical ? "x" : "y"}, {"at_mm", nm_to_mm(c.at)}, {"demand", c.demand}, {"capacity", c.capacity}};
    };
    nlohmann::json over = nlohmann::json::array();
    for (const auto& c : res.over_cuts) over.push_back(cj(c));
    out.summary["cuts"] = {{"tightest", cj(res.tightest_cut)}, {"unroutable", over}};
  }
  if (!res.escape_rings.empty()) {
    nlohmann::json rings = nlohmann::json::array();
    for (const auto& [pins, done] : res.escape_rings) rings.push_back({{"pins", pins}, {"connected", done}});
    out.summary["escape_rings"] = rings;
  }
  out.summary["time_limited"] = res.time_limited;
  if (res.time_limited) log(fmt("warning: the time limit (%.0f s) ended the search before the work budget did: the result depends on machine speed", opt.time_limit_s));
  if (res.cache_evictions > 0)
    log(fmt("note: the obstacle caches reached --class-cache-mb (%.0f MB) and were freed %ld times; a larger bound saves time (and may change the result)",
            opt.class_cache_mb, res.cache_evictions));
  out.summary["open"] = res.connections - res.routed;
  out.summary["completion_pct"] = res.connections > 0 ? std::round(10000.0 * res.routed / res.connections) / 100.0 : 100.0;
  {
    std::time_t now = std::time(nullptr);
    char date[32];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    out.summary["run"] = {{"version", std::string(version())}, {"board", name},  {"input", job.in},          {"output", job.out},
                          {"date", date},                      {"seed", opt.seed}, {"work_budget", opt.work_budget}, {"time_limit_s", opt.time_limit_s}, {"time_total_s", job.time_total_s},
                          {"variants", variants},              {"threads", threads}};
    if (!job.options_given.is_null()) out.summary["run"]["options"] = job.options_given;
  }
  if (!job.report_out.empty()) {
    // The run report (doc 18 D3): what the router read of the rules, why connections are open, and the DRC before and after.
    const auto t_report = std::chrono::steady_clock::now();
    out.summary["rules"] = report::rules_json(job.in, lb.board, rules, engine_warnings);
    if (res.routed < res.connections) {
      advice::StuckInput si;
      si.board = &lb.board;
      si.rules = &rules;
      si.result = &res;
      si.board_name = name;
      si.seconds = res.seconds;
      si.max_unrouted = 500;
      si.soft_zones = opt.soft_zones;
      si.vias_off_pads_below_mm = opt.vias_off_pads ? opt.vias_off_pads_below_mm : 0.0;
      // The package analysis searches a coarse lattice; a pin it calls dead is reported as such only if the exact proof of
      // why_open agrees (outside review of D3: it listed two USB pins the router had routed). Reuse why_open's analyser and results.
      if (!why_ea) {
        analysis::EscapeOptions eo;
        eo.soft = opt.soft_zones;
        eo.via_in_pad = opt.via_in_pad;
        why_ea = std::make_unique<analysis::EscapeAnalyser>(lb.board, rules, eo);
      }
      si.confirm_dead = [&](int pad) {
        if (const auto it = why_enclosed_cache.find(pad); it != why_enclosed_cache.end()) return it->second;
        const auto e = why_ea->run(pad);
        const bool dead = e.analysed && e.enclosed;
        why_enclosed_cache[pad] = dead;
        return dead;
      };
      auto stuck = advice::build_stuck_report(si).json;
      for (const char* k : {"task", "disclosure", "advice_schema", "tracemaker_stuck_report"}) stuck.erase(k);  // for an advisor, not a designer
      out.summary["stuck"] = std::move(stuck);
    }
    // DRC of the board the router started from and of the board as written (KiCad reads that one), zones refilled as KiCad's judge does.
    model::Board after;
    if (!job.out.empty()) {
      after = io::read_board_file(job.out).board;
    } else {
      after = lb.board;
      after.tracks.insert(after.tracks.end(), res.tracks.begin(), res.tracks.end());
      after.vias.insert(after.vias.end(), res.vias.begin(), res.vias.end());
    }
    bool zones = false;
    for (const auto& z : lb.board.zones) zones = zones || (!z.rule_area && z.net > 0);
    std::set<std::string> router_open;
    for (const auto& u : res.unrouted) router_open.insert(u.net);
    out.summary["drc"] = report::drc_json(board_before_repair ? *board_before_repair : lb.board, after, rules, zones, &router_open);
    log(fmt("report: DRC before and after%s: %d routing errors added (%.1f s)", zones ? " (zones refilled)" : "",
            out.summary["drc"]["added_routing_errors"].get<int>(), std::chrono::duration<double>(std::chrono::steady_clock::now() - t_report).count()));
    std::string json_path = job.json_out;
    if (json_path.empty()) json_path = job.report_out + ".json";
    std::ofstream(job.report_out) << report::render(out.summary, report::format_for_path(job.report_out),
                                                    std::filesystem::path(json_path).filename().string());
    if (job.json_out.empty()) std::ofstream(json_path) << out.summary.dump(1);
    log("report written to " + job.report_out + " (its numbers are the fields of " + json_path + ")");
  }
  if (!job.json_out.empty()) std::ofstream(job.json_out) << out.summary.dump(1);
  if (server && job.hold) {
    log("routing finished; viewer still serving at " + server->url() + " (Ctrl-C to quit)");
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
  }
  opt.sink = nullptr;
  return out;
}

RouteJobResult run_layer_advisor(RouteJob job, std::vector<int> counts) {
  auto log = [&](const std::string& line) {
    if (job.log) job.log(line);
  };
  std::sort(counts.begin(), counts.end());
  counts.erase(std::unique(counts.begin(), counts.end()), counts.end());
  if (counts.empty()) throw std::invalid_argument("--try-layers: no layer count given");
  if (!job.report_out.empty())
    throw std::invalid_argument("--try-layers: --report is not produced for the counts tried; route the chosen count again with --copper-layers N --report FILE");
  const auto input = io::read_board_file(job.in);
  const std::string final_out = job.out, final_json = job.json_out, final_items = job.items_out;
  nlohmann::json tried = nlohmann::json::array();
  std::optional<RouteJobResult> best;
  int best_count = 0, best_open = 0;
  std::string best_tmp;
  for (const int c : counts) {
    {  // A count the board cannot take is reported, not routed.
      auto lb = input;
      std::string why;
      io::BoardEditor ed(lb, job.opt.seed);
      if (!ed.set_copper_layer_count(c, &why)) {
        log(fmt("layers: %d copper layers not tried: %s", c, why.c_str()));
        tried.push_back({{"copper_layers", c}, {"tried", false}, {"why", why}});
        continue;
      }
    }
    RouteJob j = job;
    j.copper_layers = c;
    j.out = final_out.empty() ? std::string() : final_out + fmt(".%d-layers.tmp", c);
    j.json_out.clear();
    j.items_out.clear();
    j.hold = false;
    j.log = [&, c](const std::string& line) { log(fmt("[%d layers] ", c) + line); };
    log(fmt("layers: routing with %d copper layers", c));
    RouteJobResult r = run_route_job(std::move(j));
    const int open = r.unconnected_after_refill >= 0 ? r.unconnected_after_refill : r.result.connections - r.result.routed;
    const bool complete = r.exit_code() == 0;
    log(fmt("layers: %d copper layers: %d/%d routed%s, %zu vias, %s", c, r.result.routed, r.result.connections,
            r.unconnected_after_refill >= 0 ? fmt(", %d unconnected after the refill", r.unconnected_after_refill).c_str() : "", r.result.vias.size(),
            complete ? "complete" : "not complete"));
    tried.push_back({{"copper_layers", c}, {"tried", true}, {"routed", r.result.routed}, {"connections", r.result.connections},
                     {"unconnected_after_refill", r.unconnected_after_refill}, {"vias", r.result.vias.size()}, {"complete", complete},
                     {"seconds", r.summary.value("seconds", 0.0)}, {"time_limited", r.summary.value("time_limited", false)}});
    const std::string tmp = final_out.empty() ? std::string() : final_out + fmt(".%d-layers.tmp", c);
    if (!best || open < best_open) {
      if (!best_tmp.empty()) std::filesystem::remove(best_tmp);
      best = std::move(r);
      best_count = c;
      best_open = open;
      best_tmp = tmp;
    } else if (!tmp.empty()) {
      std::filesystem::remove(tmp);
    }
    if (complete) break;  // fewest first: the first count that completes is the answer
  }
  if (!best) throw std::runtime_error("--try-layers: the board can take none of the layer counts given");
  if (!final_out.empty()) {
    std::filesystem::rename(best_tmp, final_out);
    copy_project_files(job.in, final_out);
  }
  const bool complete = best->exit_code() == 0;
  log(complete ? fmt("layers: %d copper layers is the fewest of those tried that completes; written to %s", best_count,
                     final_out.empty() ? "(no output)" : final_out.c_str())
               : fmt("layers: no count tried completes; %d copper layers left the fewest open (%d)%s", best_count, best_open,
                     final_out.empty() ? "" : ("; written to " + final_out).c_str()));
  best->summary["layers"] = {{"tried", tried}, {"chosen", best_count}, {"complete", complete}};
  best->summary["run"]["output"] = final_out;
  best->summary["run"]["input"] = job.in;
  if (!final_items.empty()) std::ofstream(final_items) << best->items.dump();
  if (!final_json.empty()) std::ofstream(final_json) << best->summary.dump(1);
  return std::move(*best);
}

RouteJobResult run_finish(RouteJob job, std::vector<int> extra_layers, bool masks_rung, bool fresh_rung, bool chains_rung) {
  namespace fs = std::filesystem;
  auto log = [&](const std::string& line) {
    if (job.log) job.log(line);
  };
  if (job.out.empty()) throw std::invalid_argument("--finish: needs --output (each rung starts from the board the rung before wrote)");
  if (job.copper_layers > 0 && !extra_layers.empty()) throw std::invalid_argument("--finish-layers and --copper-layers: give one");
  std::sort(extra_layers.begin(), extra_layers.end());
  extra_layers.erase(std::unique(extra_layers.begin(), extra_layers.end()), extra_layers.end());
  const std::string final_out = job.out, final_json = job.json_out, final_items = job.items_out;
  const fs::path stem = fs::path(final_out).replace_extension();
  auto tmp_of = [&](int k) { return stem.string() + fmt(".finish-%d.kicad_pcb", k); };
  auto remove_tmp = [&](const std::string& pcb) {
    if (pcb.empty()) return;
    for (const char* ext : {".kicad_pcb", ".kicad_pro", ".kicad_prl", ".kicad_dru"}) fs::remove(fs::path(pcb).replace_extension(ext));
  };
  const int layers0 = io::read_board_file(job.in).board.copper_count();

  struct Rung {
    std::string name;
    bool fit = false;
    int layers = 0;  // 0 = as the board
    bool masks = false;
    bool fresh = false;  // from the board as given, not on top of the rung before
    bool chains = false; // no routing run: the rip-up chains that close are put on the board (app::measure_chains, D200)
  };
  std::vector<Rung> rungs{{"as given", false, 0, false}, {"fitted rules", true, 0, false}};
  // On top is not always the better order: with other rules the whole board may route where the earlier copper is in the way (PCBench
  // PCIE: 0 open fitted from nothing, 1-2 on top). Kept, like every rung, only when fewer connections are open.
  if (fresh_rung) rungs.push_back({"fitted rules, from the board as given", true, 0, false, true});
  if (masks_rung) rungs.push_back({"fitted rules, pad mask openings open to tracks", true, 0, true});
  // Rip-up chains before a layer is added, and once more after the last layer: a connection left by the order of the routing
  // closes when its blockers move, and that is cheaper than a layer (PCBench MonApollo: 1 open after six rungs, 0 after its chain).
  if (chains_rung) rungs.push_back({"rip-up chains", false, 0, false, false, true});
  for (const int add : extra_layers)
    if (add > 0) rungs.push_back({fmt("fitted rules%s, %d copper layers", masks_rung ? ", pad mask openings open to tracks" : "", layers0 + add), true, layers0 + add, masks_rung});
  if (chains_rung && !extra_layers.empty()) rungs.push_back({"rip-up chains", false, 0, false, false, true});

  nlohmann::json rows = nlohmann::json::array();
  std::optional<RouteJobResult> best;
  std::string best_tmp;
  int best_open = 0;
  for (std::size_t k = 0; k < rungs.size(); ++k) {
    const Rung& rg = rungs[k];
    if (rg.chains) {
      const std::string tmp = tmp_of(static_cast<int>(k));
      log(fmt("finish: rung %zu of %zu: %s (%d open)", k + 1, rungs.size(), rg.name.c_str(), best_open));
      const auto t0 = std::chrono::steady_clock::now();
      ChainsOptions co;
      co.seed = job.opt.seed;
      co.apply_out = tmp;
      const nlohmann::json cj = measure_chains(best_tmp, co, false);
      const auto& ap = cj["applied"];
      const bool written = ap.value("written", false);
      const int open = written ? ap.value("open_after", best_open) : best_open;
      const bool kept = written && open < best_open;
      rows.push_back({{"rung", rg.name}, {"open_before", best_open}, {"open_after", open}, {"kept", kept},
                      {"copper_layers", best->summary.value("copper_layers", layers0)}, {"chains", cj["tally"]},
                      {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()}});
      log(fmt("finish: rung %zu (%s): %d open%s", k + 1, rg.name.c_str(), open, kept ? "" : " (no better: discarded)"));
      if (kept) {
        copy_project_files(best_tmp, tmp);
        remove_tmp(best_tmp);
        best_tmp = tmp;
        best_open = open;
        // The summary of the rung before, with the counts of the board as it is now.
        const int conns = best->summary.value("connections", 0);
        best->summary["open"] = open;
        best->summary["routed"] = conns - open;
        if (conns > 0) best->summary["completion_pct"] = 100.0 * (conns - open) / conns;
        best->summary.erase("failures");
        fs::copy_file(best_tmp, final_out, fs::copy_options::overwrite_existing);
        copy_project_files(job.in, final_out);
      } else {
        remove_tmp(tmp);
      }
      if (best_open == 0) break;
      continue;
    }
    RouteJob j = job;
    j.out = tmp_of(static_cast<int>(k));
    j.json_out.clear();
    j.items_out.clear();
    j.hold = false;
    if (best && !rg.fresh) {
      j.in = best_tmp;
      j.reroute = false;  // what the rungs before routed stays
      j.warm_pcb.clear();
    }
    if (rg.fit) {
      // Fitted to the board as given, never to the copper an earlier rung laid: the router's own tracks are not evidence of what the designer accepted.
      if (j.fit_rules_from.empty()) j.fit_rules_from = job.in;
      j.repair = "on";
      j.repair_opt.select = "both";
      j.repair_opt.focus = true;
    }
    if (rg.layers > 0) j.copper_layers = rg.layers;
    if (rg.masks) j.opt.soft_pad_masks = true;
    j.log = [&, k](const std::string& line) { log(fmt("[rung %zu] ", k + 1) + line); };
    log(fmt("finish: rung %zu of %zu: %s%s", k + 1, rungs.size(), rg.name.c_str(), best ? fmt(" (%d open)", best_open).c_str() : ""));
    RouteJobResult r = run_route_job(std::move(j));
    const int open = r.unconnected_after_refill >= 0 ? r.unconnected_after_refill : r.result.connections - r.result.routed;
    const bool kept = !best || open < best_open;
    nlohmann::json row = {{"rung", rg.name}, {"open_before", best ? nlohmann::json(best_open) : nlohmann::json()}, {"open_after", open}, {"kept", kept},
                          {"copper_layers", rg.layers > 0 ? rg.layers : (best ? best->summary.value("copper_layers", layers0) : layers0)},
                          {"seconds", r.summary.value("seconds", 0.0)}};
    if (r.summary.contains("fitted_rules")) row["fitted_rules"] = r.summary["fitted_rules"];
    if (r.summary.contains("repair")) row["repair"] = {{"open_before", r.summary["repair"].value("open_before", 0)}, {"open_after", r.summary["repair"].value("open_after", 0)}};
    rows.push_back(row);
    log(fmt("finish: rung %zu (%s): %d open%s", k + 1, rg.name.c_str(), open, kept ? "" : " (no better: discarded)"));
    const std::string tmp = tmp_of(static_cast<int>(k));
    if (kept) {
      remove_tmp(best_tmp);
      best = std::move(r);
      best_tmp = tmp;
      best_open = open;
      // The output is written after every rung that is kept: a ladder stopped part-way (time, memory) leaves its best board, not nothing.
      fs::copy_file(best_tmp, final_out, fs::copy_options::overwrite_existing);
      copy_project_files(job.in, final_out);
    } else {
      remove_tmp(tmp);
    }
    if (best_open == 0) break;
  }
  remove_tmp(best_tmp);
  log(best_open == 0 ? fmt("finish: complete after %zu rung%s; written to %s", rows.size(), rows.size() == 1 ? "" : "s", final_out.c_str())
                     : fmt("finish: %d open after every rung; written to %s", best_open, final_out.c_str()));
  best->summary["finish"] = {{"rungs", rows}, {"complete", best_open == 0}, {"open", best_open}};
  best->summary["run"]["output"] = final_out;
  best->summary["run"]["input"] = job.in;
  if (!final_items.empty()) std::ofstream(final_items) << best->items.dump();
  if (!final_json.empty()) std::ofstream(final_json) << best->summary.dump(1);
  return std::move(*best);
}

}  // namespace tmk::app
