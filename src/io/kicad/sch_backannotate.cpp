// SPDX-License-Identifier: GPL-3.0-or-later
#include "io/kicad/sch_backannotate.hpp"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <map>
#include <queue>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <nlohmann/json.hpp>

#include "sexpr/sexpr.hpp"

namespace tmk::io::kicad {
namespace {

using sexpr::Document;
using sexpr::kNoNode;
using sexpr::NodeId;

// Quantise schematic coordinates to 0.01 mm (10 um) grid keys for exact wire/pin endpoint matching.
using GridPt = std::pair<std::int64_t, std::int64_t>;

GridPt quantise(double x, double y) {
  return {static_cast<std::int64_t>(std::llround(x * 100.0)), static_cast<std::int64_t>(std::llround(y * 100.0))};
}

std::string quote_sexpr(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"' || c == '\\') out += '\\';
    out += c;
  }
  out += '"';
  return out;
}

std::string fmt_coord(double v) {
  std::ostringstream os;
  os << std::fixed << std::setprecision(4) << v;
  std::string s = os.str();
  while (s.size() > 1 && s.back() == '0') s.pop_back();
  if (!s.empty() && s.back() == '.') s.pop_back();
  if (s == "-0") s = "0";
  return s;
}

struct LibPin {
  std::string number;
  double lx = 0, ly = 0;  // local coordinates in symbol space (Y up)
};

struct LibSymbolDef {
  std::vector<LibPin> pins;
};

// Collects all pins from a `(lib_symbols (symbol "NAME" ...))` entry (including sub-unit symbols).
void collect_lib_pins(const Document& doc, NodeId sym_node, std::vector<LibPin>& out) {
  for (const NodeId c : doc.children(sym_node)) {
    if (!doc.is_list(c)) continue;
    const auto h = doc.head(c);
    if (h == "pin") {
      const NodeId at = doc.find(c, "at");
      const NodeId num = doc.find(c, "number");
      if (at != kNoNode && num != kNoNode) {
        const auto lx = doc.number_at(at, 1);
        const auto ly = doc.number_at(at, 2);
        const std::string n = doc.str_at(num, 1);
        if (lx && ly && !n.empty()) out.push_back({n, *lx, *ly});
      }
    } else if (h == "symbol") {
      collect_lib_pins(doc, c, out);
    }
  }
}

std::map<std::string, LibSymbolDef> parse_lib_symbols(const Document& doc) {
  std::map<std::string, LibSymbolDef> defs;
  const NodeId lib = doc.find(doc.root(), "lib_symbols");
  if (lib == kNoNode) return defs;
  for (const NodeId sym : doc.find_all(lib, "symbol")) {
    const std::string id = doc.str_at(sym, 1);
    if (id.empty()) continue;
    LibSymbolDef def;
    collect_lib_pins(doc, sym, def.pins);
    defs[id] = std::move(def);
  }
  return defs;
}

// Transform symbol-local (lx, ly) (Y up) to sheet (x, y) (Y down).
std::pair<double, double> pin_to_sheet(double sx, double sy, int rot_deg, const std::string& mirror, double lx, double ly) {
  if (mirror == "x") ly = -ly;
  else if (mirror == "y") lx = -lx;
  const int r = ((rot_deg % 360) + 360) % 360;
  double rx = lx, ry = ly;
  if (r == 90) {
    rx = -ly;
    ry = lx;
  } else if (r == 180) {
    rx = -lx;
    ry = -ly;
  } else if (r == 270) {
    rx = ly;
    ry = -lx;
  }
  return {sx + rx, sy - ry};
}

struct PlacedSymbol {
  NodeId node = kNoNode;
  NodeId at_node = kNoNode;
  std::string ref;
  std::string lib_id;
  double sx = 0, sy = 0;
  int rot = 0;
  std::string mirror;  // "", "x", or "y"
};

struct LabelInfo {
  NodeId node = kNoNode;
  NodeId text_node = kNoNode;
  std::string text;
  GridPt pt{};
};

struct SheetModel {
  std::string path;
  Document doc;
  std::map<std::string, LibSymbolDef> libs;
  std::vector<PlacedSymbol> symbols;
  std::vector<LabelInfo> labels;
  std::map<GridPt, std::vector<GridPt>> wire_adj;
  std::map<GridPt, std::vector<std::size_t>> labels_at;
  std::map<GridPt, int> pin_count_at;

  static SheetModel load(const std::string& p) {
    SheetModel m{p, Document::load(p), {}, {}, {}, {}, {}, {}};
    m.libs = parse_lib_symbols(m.doc);
    for (const NodeId c : m.doc.children(m.doc.root())) {
      if (!m.doc.is_list(c)) continue;
      const auto h = m.doc.head(c);
      if (h == "symbol") {
        PlacedSymbol ps;
        ps.node = c;
        ps.at_node = m.doc.find(c, "at");
        if (const NodeId lid = m.doc.find(c, "lib_id"); lid != kNoNode) ps.lib_id = m.doc.str_at(lid, 1);
        if (const NodeId mir = m.doc.find(c, "mirror"); mir != kNoNode) ps.mirror = m.doc.str_at(mir, 1);
        if (ps.at_node != kNoNode) {
          ps.sx = m.doc.number_at(ps.at_node, 1).value_or(0.0);
          ps.sy = m.doc.number_at(ps.at_node, 2).value_or(0.0);
          ps.rot = static_cast<int>(std::llround(m.doc.number_at(ps.at_node, 3).value_or(0.0)));
        }
        for (const NodeId prop : m.doc.find_all(c, "property")) {
          if (m.doc.str_at(prop, 1) == "Reference") {
            ps.ref = m.doc.str_at(prop, 2);
            break;
          }
        }
        if (!ps.ref.empty()) {
          if (const auto it = m.libs.find(ps.lib_id); it != m.libs.end()) {
            for (const auto& lp : it->second.pins) {
              const auto [px, py] = pin_to_sheet(ps.sx, ps.sy, ps.rot, ps.mirror, lp.lx, lp.ly);
              m.pin_count_at[quantise(px, py)]++;
            }
          }
          m.symbols.push_back(std::move(ps));
        }
      } else if (h == "label" || h == "global_label" || h == "hierarchical_label") {
        const NodeId at = m.doc.find(c, "at");
        const NodeId txt = m.doc.child(c, 1);
        if (at != kNoNode && txt != kNoNode) {
          const auto lx = m.doc.number_at(at, 1);
          const auto ly = m.doc.number_at(at, 2);
          if (lx && ly) {
            const GridPt pt = quantise(*lx, *ly);
            const std::size_t idx = m.labels.size();
            m.labels.push_back({c, txt, m.doc.str(txt), pt});
            m.labels_at[pt].push_back(idx);
          }
        }
      } else if (h == "wire") {
        const NodeId pts = m.doc.find(c, "pts");
        if (pts == kNoNode) continue;
        std::vector<GridPt> poly;
        for (const NodeId xy : m.doc.find_all(pts, "xy")) {
          const auto x = m.doc.number_at(xy, 1);
          const auto y = m.doc.number_at(xy, 2);
          if (x && y) poly.push_back(quantise(*x, *y));
        }
        for (std::size_t i = 1; i < poly.size(); ++i) {
          m.wire_adj[poly[i - 1]].push_back(poly[i]);
          m.wire_adj[poly[i]].push_back(poly[i - 1]);
        }
      }
    }
    return m;
  }

  // Finds the unique label attached to `pin_pt` (directly or via wire segments that do not touch
  // any other component pin). Returns -1 if none, ambiguous, or wired to another component pin.
  int find_exclusive_label(GridPt pin_pt) const {
    std::set<GridPt> visited{pin_pt};
    std::queue<GridPt> q;
    q.push(pin_pt);
    std::set<std::size_t> found_labels;
    while (!q.empty()) {
      const GridPt cur = q.front();
      q.pop();
      if (cur != pin_pt) {
        if (const auto pit = pin_count_at.find(cur); pit != pin_count_at.end() && pit->second > 0) return -1;
      }
      if (const auto lit = labels_at.find(cur); lit != labels_at.end()) {
        for (const std::size_t idx : lit->second) found_labels.insert(idx);
      }
      if (const auto wit = wire_adj.find(cur); wit != wire_adj.end()) {
        for (const GridPt& nxt : wit->second) {
          if (visited.insert(nxt).second) q.push(nxt);
        }
      }
    }
    return found_labels.size() == 1 ? static_cast<int>(*found_labels.begin()) : -1;
  }
};

bool is_symmetric_two_pin(const LibSymbolDef& def, const std::string& pad_a, const std::string& pad_b) {
  if (def.pins.size() != 2) return false;
  const LibPin& p0 = def.pins[0];
  const LibPin& p1 = def.pins[1];
  const bool matches = (p0.number == pad_a && p1.number == pad_b) || (p0.number == pad_b && p1.number == pad_a);
  if (!matches) return false;
  return std::fabs(p0.lx + p1.lx) < 1e-3 && std::fabs(p0.ly + p1.ly) < 1e-3;
}

}  // namespace

std::vector<SchSwapEntry> read_swap_report(const std::string& json_path) {
  std::ifstream f(json_path);
  if (!f) throw std::runtime_error("cannot open swap report: " + json_path);
  nlohmann::json j;
  f >> j;
  if (!j.is_object() || !j.contains("swaps") || !j["swaps"].is_array()) {
    throw std::runtime_error("invalid swap report (missing \"swaps\" array): " + json_path);
  }
  std::vector<SchSwapEntry> out;
  for (const auto& item : j["swaps"]) {
    SchSwapEntry e;
    e.reference = item.value("footprint", "");
    e.pad_a = item.value("pad_a", "");
    e.pad_b = item.value("pad_b", "");
    e.net_a = item.value("net_a_before", "");
    e.net_b = item.value("net_b_before", "");
    if (!e.reference.empty() && !e.pad_a.empty() && !e.pad_b.empty()) out.push_back(std::move(e));
  }
  return out;
}

SchBackAnnotateResult backannotate_schematics(const std::vector<std::string>& sch_paths,
                                              const std::vector<SchSwapEntry>& swaps,
                                              bool dry_run) {
  SchBackAnnotateResult res;
  std::vector<SheetModel> sheets;
  sheets.reserve(sch_paths.size());
  for (const auto& p : sch_paths) sheets.push_back(SheetModel::load(p));

  // Track cumulative text of each label node across sequential swaps, and cumulative rotation of flipped symbols.
  std::map<std::pair<std::size_t, std::size_t>, std::string> label_text;
  std::map<std::pair<std::size_t, std::size_t>, int> sym_rot;

  for (const auto& sw : swaps) {
    bool handled = false;
    for (std::size_t si = 0; si < sheets.size() && !handled; ++si) {
      SheetModel& sh = sheets[si];
      for (std::size_t sym_i = 0; sym_i < sh.symbols.size() && !handled; ++sym_i) {
        const PlacedSymbol& ps = sh.symbols[sym_i];
        if (ps.ref != sw.reference) continue;
        const auto lit = sh.libs.find(ps.lib_id);
        if (lit == sh.libs.end()) {
          res.skipped.push_back(sw.reference + " (" + sw.pad_a + "<->" + sw.pad_b + "): lib_symbol '" + ps.lib_id + "' not found");
          handled = true;
          break;
        }
        const LibSymbolDef& def = lit->second;
        const LibPin* pa = nullptr;
        const LibPin* pb = nullptr;
        for (const auto& lp : def.pins) {
          if (lp.number == sw.pad_a) pa = &lp;
          if (lp.number == sw.pad_b) pb = &lp;
        }
        if (!pa || !pb) continue;  // multi-unit symbol: pins may live on another unit/sheet

        const int cur_rot = sym_rot.count({si, sym_i}) ? sym_rot[{si, sym_i}] : ps.rot;
        const auto [ax, ay] = pin_to_sheet(ps.sx, ps.sy, cur_rot, ps.mirror, pa->lx, pa->ly);
        const auto [bx, by] = pin_to_sheet(ps.sx, ps.sy, cur_rot, ps.mirror, pb->lx, pb->ly);
        const int la = sh.find_exclusive_label(quantise(ax, ay));
        const int lb = sh.find_exclusive_label(quantise(bx, by));

        if (la >= 0 && lb >= 0 && la != lb) {
          const auto ka = std::make_pair(si, static_cast<std::size_t>(la));
          const auto kb = std::make_pair(si, static_cast<std::size_t>(lb));
          const std::string ta = label_text.count(ka) ? label_text[ka] : sh.labels[static_cast<std::size_t>(la)].text;
          const std::string tb = label_text.count(kb) ? label_text[kb] : sh.labels[static_cast<std::size_t>(lb)].text;
          label_text[ka] = tb;
          label_text[kb] = ta;
          res.applied_label_swaps++;
          res.applied.push_back(sw.reference + " pins " + sw.pad_a + "<->" + sw.pad_b + " (labels \"" + ta + "\" <-> \"" + tb + "\" in " + sh.path + ")");
          handled = true;
        } else if (is_symmetric_two_pin(def, sw.pad_a, sw.pad_b) && ps.at_node != kNoNode) {
          const int new_rot = (cur_rot + 180) % 360;
          sym_rot[{si, sym_i}] = new_rot;
          res.applied_passive_flips++;
          res.applied.push_back(sw.reference + " pins " + sw.pad_a + "<->" + sw.pad_b + " (rotated 180 deg to " + std::to_string(new_rot) + " in " + sh.path + ")");
          handled = true;
        } else {
          res.skipped.push_back(sw.reference + " pins " + sw.pad_a + "<->" + sw.pad_b +
                                ": pins are not connected to exclusive net labels and symbol is not a 2-pin symmetric passive (manual wire edit needed)");
          handled = true;
        }
      }
    }
    if (!handled) {
      res.skipped.push_back(sw.reference + " pins " + sw.pad_a + "<->" + sw.pad_b + ": symbol or pins not found in provided schematics");
    }
  }

  // Commit final label & rotation edits to each sheet's lossless Document.
  for (const auto& [key, new_txt] : label_text) {
    SheetModel& sh = sheets[key.first];
    const LabelInfo& li = sh.labels[key.second];
    if (new_txt != li.text) sh.doc.replace(li.text_node, quote_sexpr(new_txt));
  }
  for (const auto& [key, new_rot] : sym_rot) {
    SheetModel& sh = sheets[key.first];
    const PlacedSymbol& ps = sh.symbols[key.second];
    if (new_rot != ((ps.rot % 360) + 360) % 360) {
      sh.doc.replace(ps.at_node, "(at " + fmt_coord(ps.sx) + " " + fmt_coord(ps.sy) + " " + std::to_string(new_rot) + ")");
    }
  }

  for (auto& sh : sheets) {
    if (!sh.doc.modified()) continue;
    res.modified_files.push_back(sh.path);
    if (!dry_run) {
      std::ofstream out(sh.path, std::ios::binary);
      if (!out) throw std::runtime_error("cannot write schematic: " + sh.path);
      out << sh.doc.write();
    }
  }
  return res;
}

}  // namespace tmk::io::kicad
