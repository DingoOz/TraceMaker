// SPDX-License-Identifier: GPL-3.0-or-later
#include "crules/parts.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <numbers>
#include <sstream>
#include <stdexcept>

#include "crules/names.hpp"
#include "geom/point.hpp"
#include "geom/shape.hpp"
#include "model/rules.hpp"

namespace tmk::crules {

namespace {

using jval = nlohmann::json;

std::string lower_str(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string key_norm(std::string_view s) {
  std::string out;
  for (const char c : s)
    if (std::isalnum(static_cast<unsigned char>(c))) out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool is_mpn_key(std::string_view k) {
  const std::string n = key_norm(k);
  return n == "mpn" || n == "mfrpn" || n == "mfgpn" || n == "partnumber" || n == "manufacturerpartnumber" || n == "mfrpartnumber";
}

int pattern_literal_len(std::string_view p) {
  int n = 0;
  for (char c : p)
    if (c != '*' && c != '?') ++n;
  return n;
}

// KiCad footprint-local (mm, y-down) -> board coordinate (nm, y-down), matching footprint_check.cpp / kicad_read.
Point fp_local_mm_to_board(const model::Footprint& fp, double x_mm, double y_mm) {
  const double lx = (fp.back ? -x_mm : x_mm) * 1e6;
  const double ly = y_mm * 1e6;
  const double a = fp.angle * std::numbers::pi / 180.0;
  const double c = std::cos(a), s = std::sin(a);
  const double rx = lx * c + ly * s;
  const double ry = -lx * s + ly * c;
  return Point{fp.pos.x + static_cast<Coord>(std::llround(rx)), fp.pos.y + static_cast<Coord>(std::llround(ry))};
}

std::string fmt_num(double v) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.2f", v);
  return buf;
}

std::vector<std::string> str_array(const jval& j, const char* key, const std::string& where) {
  std::vector<std::string> out;
  if (!j.contains(key)) return out;
  const auto& a = j.at(key);
  if (!a.is_array()) throw std::runtime_error(where + ": '" + key + "' must be an array");
  for (const auto& e : a) {
    if (!e.is_string()) throw std::runtime_error(where + ": '" + key + "' entries must be strings");
    out.push_back(e.get<std::string>());
  }
  return out;
}

std::string opt_str(const jval& j, const char* key) {
  if (!j.contains(key) || j.at(key).is_null()) return {};
  return j.at(key).get<std::string>();
}

std::optional<double> opt_num(const jval& j, const char* key, const std::string& where) {
  if (!j.contains(key) || j.at(key).is_null()) return std::nullopt;
  if (!j.at(key).is_number()) throw std::runtime_error(where + ": '" + key + "' must be a number");
  return j.at(key).get<double>();
}

bool has_wildcard(std::string_view s) {
  return s.find('*') != std::string_view::npos || s.find('?') != std::string_view::npos;
}

}  // namespace

const PartPin* PartSpec::pin(std::string_view number) const {
  for (const auto& p : pins)
    if (p.number == number) return &p;
  return nullptr;
}

const PartSpec* PartLibrary::find(std::string_view id) const {
  const auto it = by_id_lo.find(lower_str(id));
  return it != by_id_lo.end() ? &parts[static_cast<std::size_t>(it->second)] : nullptr;
}

PartLibrary parse_part_library(std::string_view json_text, const std::string& source) {
  jval j;
  try {
    j = jval::parse(json_text);
  } catch (const std::exception& e) {
    throw std::runtime_error(source + ": invalid JSON: " + e.what());
  }
  if (!j.is_object()) throw std::runtime_error(source + ": top-level value must be an object");
  const std::string fmt = opt_str(j, "format");
  if (fmt != "tracemaker-part-library/1")
    throw std::runtime_error(source + ": unsupported format '" + fmt + "' (expected 'tracemaker-part-library/1')");

  PartLibrary lib;
  lib.version = j.value("version", 1);
  if (j.contains("sources") && j["sources"].is_object()) {
    const auto& s = j["sources"];
    if (s.contains("kicad_symbols") && s["kicad_symbols"].is_object()) {
      lib.symbols_repo = opt_str(s["kicad_symbols"], "repo");
      lib.symbols_commit = opt_str(s["kicad_symbols"], "commit");
    }
    if (s.contains("kicad_footprints") && s["kicad_footprints"].is_object()) {
      lib.footprints_repo = opt_str(s["kicad_footprints"], "repo");
      lib.footprints_commit = opt_str(s["kicad_footprints"], "commit");
    }
  }
  if (!j.contains("parts") || !j["parts"].is_array())
    throw std::runtime_error(source + ": missing 'parts' array");

  for (std::size_t idx = 0; idx < j["parts"].size(); ++idx) {
    const auto& jp = j["parts"][idx];
    const std::string where = source + " parts[" + std::to_string(idx) + "]";
    if (!jp.is_object()) throw std::runtime_error(where + ": part entry must be an object");
    PartSpec p;
    p.id = opt_str(jp, "id");
    if (p.id.empty()) throw std::runtime_error(where + ": missing 'id'");
    const std::string pwhere = source + " part '" + p.id + "'";
    p.category = opt_str(jp, "category");
    if (p.category.empty()) throw std::runtime_error(pwhere + ": missing 'category'");
    p.kicad_symbol = opt_str(jp, "kicad_symbol");
    p.kicad_footprint = opt_str(jp, "kicad_footprint");
    p.datasheet_url = opt_str(jp, "datasheet_url");
    p.description = opt_str(jp, "description");
    p.keywords = opt_str(jp, "keywords");
    p.pad_count = jp.value("pad_count", 0);

    if (jp.contains("match")) {
      const auto& m = jp["match"];
      if (!m.is_object()) throw std::runtime_error(pwhere + ": 'match' must be an object");
      p.match_value = str_array(m, "value", pwhere);
      p.match_lib_id = str_array(m, "lib_id", pwhere);
    }

    if (jp.contains("pins")) {
      if (!jp["pins"].is_array()) throw std::runtime_error(pwhere + ": 'pins' must be an array");
      p.pins.reserve(jp["pins"].size());
      for (const auto& jpin : jp["pins"]) {
        PartPin pin;
        if (jpin.is_array() && jpin.size() >= 2) {
          // Compact tuple form: ["number", "name", "type"]
          pin.number = jpin[0].is_string() ? jpin[0].get<std::string>() : std::string{};
          pin.name = jpin[1].is_string() ? jpin[1].get<std::string>() : std::string{};
          pin.type = (jpin.size() >= 3 && jpin[2].is_string()) ? jpin[2].get<std::string>() : std::string{};
        } else if (jpin.is_object()) {
          // Verbose object form: {"number": "...", "name": "...", "type": "..."}
          pin.number = opt_str(jpin, "number");
          pin.name = opt_str(jpin, "name");
          pin.type = opt_str(jpin, "type");
        } else {
          throw std::runtime_error(pwhere + ": pin entry must be an object or [number, name, type] array");
        }
        if (pin.number.empty()) throw std::runtime_error(pwhere + ": pin missing 'number'");
        p.pins.push_back(std::move(pin));
      }
    }

    if (jp.contains("exposed_pad")) {
      const auto& ep = jp["exposed_pad"];
      if (!ep.is_object()) throw std::runtime_error(pwhere + ": 'exposed_pad' must be an object");
      PartExposedPad e;
      e.pad = opt_str(ep, "pad");
      if (ep.contains("size_mm") && ep["size_mm"].is_array() && ep["size_mm"].size() == 2) {
        e.w_mm = ep["size_mm"][0].get<double>();
        e.h_mm = ep["size_mm"][1].get<double>();
      }
      e.embedded_vias = ep.value("embedded_vias", 0);
      e.via_drill_mm = ep.value("via_drill_mm", 0.0);
      p.exposed_pad = std::move(e);
    }

    if (jp.contains("keepouts")) {
      if (!jp["keepouts"].is_array()) throw std::runtime_error(pwhere + ": 'keepouts' must be an array");
      for (const auto& jk : jp["keepouts"]) {
        if (!jk.is_object()) throw std::runtime_error(pwhere + ": keepout must be an object");
        PartKeepout ko;
        ko.name = opt_str(jk, "name");
        ko.source = opt_str(jk, "source");
        ko.layers = opt_str(jk, "layers");
        if (ko.layers != "all" && ko.layers != "same" && ko.layers != "adjacent" && ko.layers != "same_adjacent")
          throw std::runtime_error(pwhere + ": invalid keepout layers '" + ko.layers + "'");
        for (const auto& d : str_array(jk, "disallow", pwhere)) {
          if (d == "tracks") ko.tracks = true;
          else if (d == "vias") ko.vias = true;
          else if (d == "pads") ko.pads = true;
          else if (d == "pour") ko.pour = true;
          else if (d == "footprints") ko.footprints = true;
          else throw std::runtime_error(pwhere + ": invalid keepout disallow '" + d + "'");
        }
        if (!jk.contains("polygon_mm") || !jk["polygon_mm"].is_array() || jk["polygon_mm"].size() < 3)
          throw std::runtime_error(pwhere + ": keepout polygon_mm needs at least 3 points");
        for (const auto& pt : jk["polygon_mm"]) {
          if (!pt.is_array() || pt.size() != 2 || !pt[0].is_number() || !pt[1].is_number())
            throw std::runtime_error(pwhere + ": keepout point must be [x, y] numbers");
          const double x = pt[0].get<double>(), y = pt[1].get<double>();
          if (!std::isfinite(x) || !std::isfinite(y))
            throw std::runtime_error(pwhere + ": keepout point must be finite");
          ko.polygon_mm.emplace_back(x, y);
        }
        p.keepouts.push_back(std::move(ko));
      }
    }

    if (jp.contains("datasheet_limits") && jp["datasheet_limits"].is_object()) {
      const auto& dl = jp["datasheet_limits"];
      p.limits.citation = opt_str(dl, "citation");
      p.limits.supply_v_min = opt_num(dl, "supply_v_min", pwhere);
      p.limits.supply_v_max = opt_num(dl, "supply_v_max", pwhere);
      p.limits.max_current_a = opt_num(dl, "max_current_a", pwhere);
      p.limits.max_voltage_v = opt_num(dl, "max_voltage_v", pwhere);
      if (dl.contains("thermal_vias") && dl["thermal_vias"].is_object()) {
        const auto& tv = dl["thermal_vias"];
        PartThermalVias t;
        t.count_min = tv.value("count_min", 0);
        t.drill_mm = tv.value("drill_mm", 0.0);
        t.pitch_mm = tv.value("pitch_mm", 0.0);
        p.limits.thermal_vias = t;
      }
      if (dl.contains("rule_overrides") && dl["rule_overrides"].is_object()) {
        for (const auto& [rid, params] : dl["rule_overrides"].items()) {
          p.limits.rule_overrides[rid] = nlohmann::ordered_json::parse(params.dump());
        }
      }
    }

    const int pidx = static_cast<int>(lib.parts.size());
    const std::string id_lo = lower_str(p.id);
    lib.by_id_lo.emplace(id_lo, pidx);
    for (const auto& pat : p.match_value) {
      std::string plo = lower_str(pat);
      if (has_wildcard(plo)) {
        lib.value_wildcards.push_back({std::move(plo), pat, pidx, pattern_literal_len(pat)});
      } else {
        lib.by_exact_val_lo.emplace(std::move(plo), pidx);
      }
    }
    for (const auto& pat : p.match_lib_id) {
      lib.lib_id_wildcards.push_back({lower_str(pat), pat, pidx, pattern_literal_len(pat)});
    }
    lib.parts.push_back(std::move(p));
  }
  return lib;
}

PartLibrary load_part_library_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read part library file: " + path);
  std::ostringstream ss;
  ss << in.rdbuf();
  return parse_part_library(ss.str(), path);
}

const PartLibrary& builtin_part_library() {
  static const PartLibrary kLib = parse_part_library(builtin_part_library_json(), "built-in part library");
  return kLib;
}

const PartSpec* match_part(const PartLibrary& lib, const model::Footprint& fp, std::string* matched_by) {
  std::vector<std::string> mpns;
  for (const auto& [k, v] : fp.properties)
    if (!v.empty() && is_mpn_key(k)) mpns.push_back(lower_str(v));
  const std::string val_lo = lower_str(fp.value);
  const std::string lib_lo = lower_str(fp.lib_id);

  // Score: tier (MPN=3000, exact id/value=2000, lib_id=1000) + literal length; deterministic tie-break by library order.
  int best_idx = -1;
  int best_score = -1;
  std::string best_how;

  auto consider = [&](int idx, int s, std::string h) {
    if (s > best_score || (s == best_score && (best_idx < 0 || idx < best_idx))) {
      best_score = s;
      best_idx = idx;
      best_how = std::move(h);
    }
  };

  // O(1) exact lookups first (MPN, then value)
  for (const auto& m : mpns) {
    if (auto it = lib.by_id_lo.find(m); it != lib.by_id_lo.end()) {
      const auto& p = lib.parts[static_cast<std::size_t>(it->second)];
      consider(it->second, 3500 + static_cast<int>(m.size()), "mpn:" + p.id);
    }
    if (auto it = lib.by_exact_val_lo.find(m); it != lib.by_exact_val_lo.end()) {
      const auto& p = lib.parts[static_cast<std::size_t>(it->second)];
      consider(it->second, 3000 + static_cast<int>(m.size()), "mpn:" + p.id);
    }
  }
  if (!val_lo.empty()) {
    if (auto it = lib.by_id_lo.find(val_lo); it != lib.by_id_lo.end()) {
      const auto& p = lib.parts[static_cast<std::size_t>(it->second)];
      consider(it->second, 2500 + static_cast<int>(val_lo.size()), "value:" + p.id);
    }
    if (auto it = lib.by_exact_val_lo.find(val_lo); it != lib.by_exact_val_lo.end()) {
      const auto& p = lib.parts[static_cast<std::size_t>(it->second)];
      consider(it->second, 2000 + static_cast<int>(val_lo.size()), "value:" + p.id);
    }
  }

  // Wildcard checks (pre-lowercased; skipped entirely if an exact MPN hit already beat the wildcard tier!)
  if (best_score < 3500 && (!mpns.empty() || !val_lo.empty())) {
    for (const auto& w : lib.value_wildcards) {
      for (const auto& m : mpns)
        if (model::wildcard_match(w.pattern_lo, m)) consider(w.part_idx, 3000 + w.lit_len, "mpn:" + w.pattern_raw);
      if (best_score < 3000 && !val_lo.empty() && model::wildcard_match(w.pattern_lo, val_lo))
        consider(w.part_idx, 2000 + w.lit_len, "value:" + w.pattern_raw);
    }
  }
  if (best_score < 2000 && !lib_lo.empty()) {
    for (const auto& w : lib.lib_id_wildcards) {
      if (model::wildcard_match(w.pattern_lo, lib_lo)) consider(w.part_idx, 1000 + w.lit_len, "lib_id:" + w.pattern_raw);
    }
  }

  if (best_idx < 0) return nullptr;
  if (matched_by) *matched_by = std::move(best_how);
  return &lib.parts[static_cast<std::size_t>(best_idx)];
}

std::vector<PartMatch> match_board_parts(const model::Board& b, const PartLibrary& lib) {
  std::vector<PartMatch> out;
  for (std::size_t fi = 0; fi < b.footprints.size(); ++fi) {
    const auto& fp = b.footprints[fi];
    std::string how;
    const PartSpec* p = match_part(lib, fp, &how);
    if (!p) continue;
    PartMatch m;
    m.footprint = static_cast<int>(fi);
    m.part = p;
    m.matched_by = std::move(how);
    for (int pi : fp.pads) {
      const auto& pad = b.pads[static_cast<std::size_t>(pi)];
      if (!pad.pinfunction.empty()) {
        ++m.pads_with_pin_name;
      } else if (const PartPin* pp = p->pin(pad.number); pp && !pp->name.empty()) {
        ++m.pins_enriched;
      }
    }
    out.push_back(std::move(m));
  }
  std::sort(out.begin(), out.end(), [&](const PartMatch& a, const PartMatch& c) {
    return natural_less(b.footprints[static_cast<std::size_t>(a.footprint)].reference,
                        b.footprints[static_cast<std::size_t>(c.footprint)].reference);
  });
  return out;
}

model::Board enrich_board_pins(const model::Board& b, const PartLibrary& lib, std::vector<PartMatch>* matches) {
  model::Board out = b;
  auto ms = match_board_parts(b, lib);
  for (const auto& m : ms) {
    const auto& fp = out.footprints[static_cast<std::size_t>(m.footprint)];
    for (int pi : fp.pads) {
      auto& pad = out.pads[static_cast<std::size_t>(pi)];
      if (!pad.pinfunction.empty()) continue;
      if (const PartPin* pp = m.part->pin(pad.number)) {
        if (!pp->name.empty()) pad.pinfunction = pp->name;
        if (pad.pintype.empty() && !pp->type.empty()) pad.pintype = pp->type;
      }
    }
  }
  if (matches) *matches = std::move(ms);
  return out;
}

std::vector<GeneratedKeepout> generate_part_keepouts(const model::Board& b, const PartLibrary& lib) {
  std::vector<GeneratedKeepout> out;
  const int nl = b.copper_count();
  if (nl <= 0) return out;
  const auto matches = match_board_parts(b, lib);
  for (const auto& m : matches) {
    if (m.part->keepouts.empty()) continue;
    const auto& fp = b.footprints[static_cast<std::size_t>(m.footprint)];
    for (std::size_t ki = 0; ki < m.part->keepouts.size(); ++ki) {
      const auto& ko = m.part->keepouts[ki];
      std::vector<Point> poly;
      poly.reserve(ko.polygon_mm.size());
      for (const auto& [x, y] : ko.polygon_mm) poly.push_back(fp_local_mm_to_board(fp, x, y));
      if (poly.size() < 3) continue;

      model::LayerMask mask = 0;
      if (ko.layers == "all") {
        for (int l = 0; l < nl; ++l) mask |= model::layer_bit(l);
      } else if (ko.layers == "same") {
        mask = model::layer_bit(fp.back ? nl - 1 : 0);
      } else if (ko.layers == "adjacent") {
        if (nl >= 2) mask = model::layer_bit(fp.back ? nl - 2 : 1);
      } else if (ko.layers == "same_adjacent") {
        mask = model::layer_bit(fp.back ? nl - 1 : 0);
        if (nl >= 2) mask |= model::layer_bit(fp.back ? nl - 2 : 1);
      }
      if (!mask) continue;

      // Safety guard (doc 15 §2.3): never emit a generated part keep-out on a layer where it covers an electrical
      // pad (e.g. when a board uses an alternate footprint package whose pad coordinates differ from the library's).
      model::LayerMask safe_mask = 0;
      for (int l = 0; l < nl; ++l) {
        if (!(mask & model::layer_bit(l))) continue;
        bool covers_pad = false;
        for (const auto& pad : b.pads) {
          if (pad.net <= 0 || !(pad.copper & model::layer_bit(l))) continue;
          if (geom::point_in_polygon(pad.pos, poly)) {
            covers_pad = true;
            break;
          }
        }
        if (!covers_pad) safe_mask |= model::layer_bit(l);
      }
      if (!safe_mask) continue;

      GeneratedKeepout g;
      g.rule = "PART:" + m.part->id;
      g.ref = fp.reference;
      g.instance = -1;
      g.zone.rule_area = true;
      g.zone.keepout_tracks = ko.tracks;
      g.zone.keepout_vias = ko.vias;
      g.zone.keepout_pads = ko.pads;
      g.zone.keepout_pour = ko.pour;
      g.zone.keepout_footprints = ko.footprints;
      g.zone.name = "tmk:PART:" + m.part->id + ":" + fp.reference + (m.part->keepouts.size() > 1 ? ("#" + std::to_string(ki + 1)) : "");
      g.zone.copper = safe_mask;
      for (int l = 0; l < nl; ++l)
        if (safe_mask & model::layer_bit(l)) g.zone.layers.push_back(b.copper_name(l));
      g.zone.outline.push_back(std::move(poly));
      out.push_back(std::move(g));
    }
  }
  return out;
}

std::string part_library_list_text(const PartLibrary& lib) {
  std::ostringstream s;
  s << "TraceMaker built-in part library (v" << lib.version << ", " << lib.parts.size() << " parts";
  if (!lib.symbols_commit.empty()) s << ", kicad-symbols@" << lib.symbols_commit;
  if (!lib.footprints_commit.empty()) s << ", kicad-footprints@" << lib.footprints_commit;
  s << ")\n";
  for (const auto& p : lib.parts) {
    char row[256];
    std::snprintf(row, sizeof row, "  %-28s %-16s %3zu pins", p.id.c_str(), p.category.c_str(), p.pins.size());
    s << row;
    if (!p.keepouts.empty()) s << "  [" << p.keepouts.size() << " keepout" << (p.keepouts.size() == 1 ? "" : "s") << "]";
    if (p.exposed_pad) s << "  [EP " << fmt_num(p.exposed_pad->w_mm) << "x" << fmt_num(p.exposed_pad->h_mm) << "mm]";
    if (p.limits.max_current_a) s << "  [Imax " << fmt_num(*p.limits.max_current_a) << "A]";
    s << "\n";
  }
  return s.str();
}

std::string part_detail_text(const PartSpec& p) {
  std::ostringstream s;
  s << "Part: " << p.id << "  (category: " << p.category << ")\n";
  if (!p.description.empty()) s << "  description: " << p.description << "\n";
  if (!p.kicad_symbol.empty()) s << "  kicad_symbol: " << p.kicad_symbol << "\n";
  if (!p.kicad_footprint.empty()) s << "  kicad_footprint: " << p.kicad_footprint << "\n";
  if (!p.datasheet_url.empty()) s << "  datasheet: " << p.datasheet_url << "\n";
  if (!p.limits.citation.empty()) s << "  citation: " << p.limits.citation << "\n";
  if (p.limits.supply_v_min && p.limits.supply_v_max)
    s << "  supply: " << fmt_num(*p.limits.supply_v_min) << " .. " << fmt_num(*p.limits.supply_v_max) << " V\n";
  if (p.limits.max_current_a) s << "  max_current: " << fmt_num(*p.limits.max_current_a) << " A\n";
  if (p.limits.max_voltage_v) s << "  max_voltage: " << fmt_num(*p.limits.max_voltage_v) << " V\n";
  if (p.exposed_pad) {
    s << "  exposed_pad: pin " << p.exposed_pad->pad << " (" << fmt_num(p.exposed_pad->w_mm) << " x " << fmt_num(p.exposed_pad->h_mm) << " mm";
    if (p.exposed_pad->embedded_vias > 0)
      s << ", " << p.exposed_pad->embedded_vias << " thermal vias @ " << fmt_num(p.exposed_pad->via_drill_mm) << " mm drill";
    s << ")\n";
  }
  if (p.limits.thermal_vias) {
    const auto& tv = *p.limits.thermal_vias;
    s << "  thermal_vias_spec: >= " << tv.count_min << " vias, drill " << fmt_num(tv.drill_mm) << " mm, pitch " << fmt_num(tv.pitch_mm) << " mm\n";
  }
  for (const auto& ko : p.keepouts) {
    s << "  keepout '" << ko.name << "' (" << ko.layers << ", " << ko.polygon_mm.size() << " pts, source: " << ko.source << "): disallow";
    if (ko.tracks) s << " tracks";
    if (ko.vias) s << " vias";
    if (ko.pads) s << " pads";
    if (ko.pour) s << " pour";
    if (ko.footprints) s << " footprints";
    s << "\n";
  }
  for (const auto& [rid, params] : p.limits.rule_overrides)
    s << "  rule_override " << rid << ": " << params.dump() << "\n";
  s << "  pins (" << p.pins.size() << "):\n";
  for (const auto& pin : p.pins) {
    char row[128];
    std::snprintf(row, sizeof row, "    %-6s %-22s (%s)\n", pin.number.c_str(), pin.name.empty() ? "~" : pin.name.c_str(), pin.type.c_str());
    s << row;
  }
  return s.str();
}

std::string part_matches_text(const model::Board& b, const PartLibrary& lib, const std::vector<PartMatch>& matches,
                              const std::vector<GeneratedKeepout>& keepouts) {
  std::ostringstream s;
  s << "Part library matches (" << matches.size() << " of " << b.footprints.size() << " footprints, library v" << lib.version
    << ", " << lib.parts.size() << " parts)\n";
  for (const auto& m : matches) {
    const auto& fp = b.footprints[static_cast<std::size_t>(m.footprint)];
    s << "  " << fp.reference << " (" << fp.value << ") -> " << m.part->id << " [" << m.part->category << ", " << m.matched_by << "]";
    if (m.pins_enriched > 0) s << "  +" << m.pins_enriched << " pin names enriched";
    if (!m.part->keepouts.empty()) s << "  " << m.part->keepouts.size() << " keepout(s)";
    s << "\n";
    if (!m.part->datasheet_url.empty()) s << "    datasheet: " << m.part->datasheet_url << "\n";
    if (!m.part->limits.citation.empty()) s << "    limits: " << m.part->limits.citation;
    if (m.part->limits.supply_v_min && m.part->limits.supply_v_max)
      s << " (" << fmt_num(*m.part->limits.supply_v_min) << "-" << fmt_num(*m.part->limits.supply_v_max) << "V";
    if (m.part->limits.max_current_a) s << ", Imax " << fmt_num(*m.part->limits.max_current_a) << "A";
    if (m.part->limits.supply_v_min && m.part->limits.supply_v_max) s << ")";
    if (!m.part->limits.citation.empty()) s << "\n";
  }
  if (!keepouts.empty()) {
    s << "  generated part keep-outs (" << keepouts.size() << "):\n";
    for (const auto& k : keepouts) {
      s << "    " << k.zone.name << " (" << k.zone.layers.size() << " copper layer(s), " << k.zone.outline.front().size() << " vertices)\n";
    }
  }
  return s.str();
}

nlohmann::json part_matches_json(const model::Board& b, const PartLibrary& lib, const std::vector<PartMatch>& matches,
                                 const std::vector<GeneratedKeepout>& keepouts) {
  nlohmann::json j = nlohmann::json::object();
  j["format"] = "tracemaker-part-matches/1";
  j["library_version"] = lib.version;
  j["library_parts"] = lib.parts.size();
  j["kicad_symbols_commit"] = lib.symbols_commit;
  j["kicad_footprints_commit"] = lib.footprints_commit;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : matches) {
    const auto& fp = b.footprints[static_cast<std::size_t>(m.footprint)];
    nlohmann::json item = {
        {"ref", fp.reference},
        {"value", fp.value},
        {"lib_id", fp.lib_id},
        {"part_id", m.part->id},
        {"category", m.part->category},
        {"matched_by", m.matched_by},
        {"kicad_symbol", m.part->kicad_symbol},
        {"datasheet_url", m.part->datasheet_url},
        {"pins_in_library", m.part->pins.size()},
        {"pins_enriched", m.pins_enriched},
        {"keepout_count", m.part->keepouts.size()},
    };
    if (!m.part->limits.citation.empty()) item["citation"] = m.part->limits.citation;
    if (m.part->limits.max_current_a) item["max_current_a"] = *m.part->limits.max_current_a;
    if (m.part->limits.supply_v_min) item["supply_v_min"] = *m.part->limits.supply_v_min;
    if (m.part->limits.supply_v_max) item["supply_v_max"] = *m.part->limits.supply_v_max;
    arr.push_back(std::move(item));
  }
  j["matches"] = std::move(arr);
  nlohmann::json karr = nlohmann::json::array();
  for (const auto& k : keepouts) {
    nlohmann::json poly = nlohmann::json::array();
    for (const auto& pt : k.zone.outline.front()) poly.push_back({pt.x, pt.y});
    karr.push_back({
        {"name", k.zone.name},
        {"ref", k.ref},
        {"rule", k.rule},
        {"layers", k.zone.layers},
        {"tracks", k.zone.keepout_tracks},
        {"vias", k.zone.keepout_vias},
        {"pads", k.zone.keepout_pads},
        {"pour", k.zone.keepout_pour},
        {"footprints", k.zone.keepout_footprints},
        {"polygon_nm", std::move(poly)},
    });
  }
  j["keepouts"] = std::move(karr);
  return j;
}

}  // namespace tmk::crules
