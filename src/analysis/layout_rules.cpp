// SPDX-License-Identifier: GPL-3.0-or-later
#include "analysis/layout_rules.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <tuple>
#include <utility>

#include "analysis/return_path.hpp"
#include "crules/names.hpp"
#include "drc/rule_engine.hpp"
#include "geom/shape.hpp"
#include "passes/power_integrity.hpp"
#include "route/diff_pair.hpp"

namespace tmk::analysis {
namespace {

double dist_nm(geom::Point a, geom::Point b) {
  return std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
}

bool contains_ci(std::string_view hay, std::string_view needle) {
  return crules::upper(hay).find(crules::upper(needle)) != std::string::npos;
}

bool is_antenna_footprint(const model::Footprint& fp) {
  static constexpr const char* kKeys[] = {"ANT", "ESP32", "ESP8266", "WROOM", "WROVER", "NRF52", "NRF53", "LORA", "RF_MODULE", "CHIP_ANTENNA"};
  for (const char* k : kKeys) {
    if (contains_ci(fp.lib_id, k) || contains_ci(fp.value, k) || contains_ci(fp.reference, k)) return true;
  }
  return false;
}

bool is_high_speed_name(std::string_view name) {
  const std::string u = crules::upper(crules::net_leaf(name));
  static constexpr const char* kKeys[] = {"CLK", "USB", "DDR", "HDMI", "ETH", "SPI", "QSPI", "MIPI", "PCIE", "XTAL", "OSC", "MDIO", "RGMII", "SDIO"};
  for (const char* k : kKeys)
    if (u.find(k) != std::string::npos) return true;
  return false;
}

bool is_switching_net_name(std::string_view name) {
  const std::string u = crules::upper(crules::net_leaf(name));
  if (u == "SW" || u == "LX" || u == "PH" || u == "PHASE" || u == "SWITCH") return true;
  return u.rfind("SW_", 0) == 0 || u.rfind("BUCK_", 0) == 0 || u.rfind("BOOST_", 0) == 0 || u.rfind("LX_", 0) == 0;
}

bool is_debug_or_bus_name(std::string_view name) {
  const std::string u = crules::upper(crules::net_leaf(name));
  static constexpr const char* kKeys[] = {"SWD", "JTAG", "UART", "TX", "RX", "I2C", "SDA", "SCL", "SPI", "CAN", "RESET", "NRST"};
  for (const char* k : kKeys)
    if (u.find(k) != std::string::npos) return true;
  return false;
}

bool is_leadless_package(const model::Footprint& fp) {
  if (fp.pads.size() < 8) return false;
  return contains_ci(fp.lib_id, "QFN") || contains_ci(fp.lib_id, "DFN") || contains_ci(fp.lib_id, "BGA");
}

bool is_exposed_thermal_pad(const model::Board& board, const model::Pad& pad, Coord min_size) {
  if (pad.type != model::PadType::Smd || pad.footprint < 0) return false;
  if (pad.size_x < min_size || pad.size_y < min_size) return false;
  const auto& fp = board.footprints[static_cast<std::size_t>(pad.footprint)];
  return fp.pads.size() >= 4;
}

bool point_in_pad_bbox(geom::Point pt, const model::Pad& pad) {
  const double rad = pad.angle * 3.14159265358979323846 / 180.0;
  const double c = std::fabs(std::cos(rad)), s = std::fabs(std::sin(rad));
  const double hw = 0.5 * (static_cast<double>(pad.size_x) * c + static_cast<double>(pad.size_y) * s);
  const double hh = 0.5 * (static_cast<double>(pad.size_x) * s + static_cast<double>(pad.size_y) * c);
  return std::fabs(static_cast<double>(pt.x - pad.pos.x)) <= hw && std::fabs(static_cast<double>(pt.y - pad.pos.y)) <= hh;
}

}  // namespace

LayoutAuditReport audit_layout_rules(const model::Board& board, const model::DesignRules& rules, const LayoutAuditOptions& opt) {
  LayoutAuditReport rep;
  auto add = [&](int num, const char* rname, const std::string& sev, const std::string& target, const std::string& msg,
                 geom::Point pos = {}, bool has_pos = false) {
    rep.findings.push_back({num, rname, sev, target, msg, pos, has_pos});
    ++rep.counts_by_rule[num];
  };

  const drc::RuleEngine re(board, rules);
  const auto pairs = route::named_pairs(board, re);
  std::set<model::NetId> pair_net_set;
  for (const auto& [a, b] : pairs) pair_net_set.insert(a), pair_net_set.insert(b);

  const model::LayerMask all_copper = board.copper_count() > 0 ? ((model::LayerMask{1} << board.copper_count()) - 1) : 0;

  // Identify exposed thermal pads upfront (used by Rule 9 and exempted in Rule 11).
  std::vector<bool> pad_is_thermal(board.pads.size(), false);
  for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
    pad_is_thermal[pi] = is_exposed_thermal_pad(board, board.pads[pi], opt.thermal_pad_min_size);
  }

  // ---- Rule 1 (#101): Plane Splits & Return Path ----
  if (opt.check_plane_splits && board.copper_count() >= 2) {
    bool has_plane = false;
    for (const auto& z : board.zones)
      if (!z.rule_area && z.net > 0 && !z.fills.empty()) has_plane = true;
    if (has_plane) {
      std::set<model::NetId> sig_nets;
      for (const auto& t : board.tracks) {
        if (t.net <= 0) continue;
        const std::string& nm = board.nets[static_cast<std::size_t>(t.net)].name;
        if (!crules::power_like_name(nm) && !crules::ground_like_name(nm)) sig_nets.insert(t.net);
      }
      ReturnPathOptions rpo;
      for (const model::NetId nid : sig_nets) {
        if (rpo.name_patterns.size() >= 64) break;
        rpo.name_patterns.push_back(board.nets[static_cast<std::size_t>(nid)].name);
      }
      if (!rpo.name_patterns.empty()) {
        const auto rp = analyse_return_paths(board, rules, rpo);
        for (const auto& nr : rp.nets) {
          if (nr.split_count > 0 || nr.detour_mm > 2.0) {
            add(1, "Never Route Signals Across a Plane Split", nr.split_count > 0 ? "error" : "warning", nr.name,
                "signal crosses reference plane split/void (" + std::to_string(nr.split_count) + " split(s), " +
                    std::to_string(static_cast<int>(std::llround(nr.detour_mm))) + " mm return detour)");
          }
        }
      }
    }
  }

  // ---- Rule 2 (#102): Decoupling Capacitors ----
  {
    bool has_gnd_zone_other = false;
    for (const auto& z : board.zones)
      if (!z.rule_area && z.net > 0 && crules::ground_like_name(board.nets[static_cast<std::size_t>(z.net)].name))
        has_gnd_zone_other = true;

    for (std::size_t fi = 0; fi < board.footprints.size(); ++fi) {
      const auto& fp = board.footprints[fi];
      if (crules::ref_letters(fp.reference) != "C" || fp.pads.size() != 2) continue;
      const auto& p0 = board.pads[static_cast<std::size_t>(fp.pads[0])];
      const auto& p1 = board.pads[static_cast<std::size_t>(fp.pads[1])];
      if (p0.net <= 0 || p1.net <= 0 || p0.net == p1.net) continue;
      const std::string& n0 = board.nets[static_cast<std::size_t>(p0.net)].name;
      const std::string& n1 = board.nets[static_cast<std::size_t>(p1.net)].name;
      const model::Pad* pwr_pad = nullptr;
      const model::Pad* gnd_pad = nullptr;
      if (crules::ground_like_name(n0) && crules::power_like_name(n1) && !crules::ground_like_name(n1)) {
        gnd_pad = &p0;
        pwr_pad = &p1;
      } else if (crules::ground_like_name(n1) && crules::power_like_name(n0) && !crules::ground_like_name(n0)) {
        gnd_pad = &p1;
        pwr_pad = &p0;
      } else {
        continue;
      }

      double best_ic_mm = 1e9;
      for (const auto& op : board.pads) {
        if (op.net != pwr_pad->net || op.footprint < 0 || static_cast<std::size_t>(op.footprint) == fi) continue;
        const std::string ref_l = crules::ref_letters(board.footprints[static_cast<std::size_t>(op.footprint)].reference);
        if (ref_l == "C") continue;
        best_ic_mm = std::min(best_ic_mm, dist_nm(pwr_pad->pos, op.pos) / 1e6);
      }
      if (best_ic_mm < 1e8 && best_ic_mm > opt.decap_max_pin_mm) {
        add(2, "Never Place Decoupling Capacitors Far from the Pin", "warning", fp.reference,
            "decoupling capacitor is " + std::to_string(static_cast<int>(std::llround(best_ic_mm * 10.0)) / 10.0) +
                " mm from nearest active power pin (max " + std::to_string(opt.decap_max_pin_mm) + " mm)",
            pwr_pad->pos, true);
      }

      if (has_gnd_zone_other && board.copper_count() >= 2 && (gnd_pad->copper & all_copper) != all_copper) {
        double best_via_mm = 1e9;
        for (const auto& v : board.vias)
          if (v.net == gnd_pad->net) best_via_mm = std::min(best_via_mm, dist_nm(gnd_pad->pos, v.pos) / 1e6);
        for (const auto& op : board.pads)
          if (op.net == gnd_pad->net && (op.copper & all_copper) == all_copper)
            best_via_mm = std::min(best_via_mm, dist_nm(gnd_pad->pos, op.pos) / 1e6);
        if (best_via_mm > opt.decap_max_gnd_via_mm) {
          add(2, "Never Place Decoupling Capacitors Far from the Pin", "warning", fp.reference,
              "decoupling capacitor GND pad lacks a nearby GND via within " + std::to_string(opt.decap_max_gnd_via_mm) + " mm",
              gnd_pad->pos, true);
        }
      }
    }
  }

  // ---- Rule 3 (#103): Antenna Keep-Outs ----
  {
    std::vector<const model::Zone*> keepouts;
    for (const auto& z : board.zones)
      if (z.rule_area && (z.keepout_tracks || z.keepout_pour || z.keepout_vias) && !z.outline.empty()) keepouts.push_back(&z);

    for (const auto& fp : board.footprints) {
      if (!is_antenna_footprint(fp)) continue;
      bool has_ko = false;
      for (const auto* z : keepouts) {
        if (geom::point_in_polygon(fp.pos, z->outline.front())) {
          has_ko = true;
          break;
        }
        for (const auto& pt : z->outline.front()) {
          if (dist_nm(fp.pos, pt) <= 15'000'000) {
            has_ko = true;
            break;
          }
        }
        if (has_ko) break;
      }
      if (!has_ko) {
        add(3, "Never Put Copper Under an Antenna", "warning", fp.reference,
            "RF/antenna footprint (" + fp.lib_id + ") has no nearby copper/pour keep-out rule area", fp.pos, true);
      }
    }

    for (const auto* z : keepouts) {
      const auto& poly = z->outline.front();
      if (z->keepout_tracks) {
        for (const auto& t : board.tracks) {
          if (!(z->copper & model::layer_bit(t.layer))) continue;
          const geom::Point mid{(t.a.x + t.b.x) / 2, (t.a.y + t.b.y) / 2};
          if (geom::point_in_polygon(t.a, poly) || geom::point_in_polygon(t.b, poly) || geom::point_in_polygon(mid, poly)) {
            const std::string nm = t.net > 0 ? board.nets[static_cast<std::size_t>(t.net)].name : "unnetted";
            add(3, "Never Put Copper Under an Antenna", "error", nm, "track enters copper keep-out rule area", mid, true);
          }
        }
      }
      if (z->keepout_vias) {
        for (const auto& v : board.vias) {
          if (geom::point_in_polygon(v.pos, poly)) {
            const std::string nm = v.net > 0 ? board.nets[static_cast<std::size_t>(v.net)].name : "unnetted";
            add(3, "Never Put Copper Under an Antenna", "error", nm, "via placed inside keep-out rule area", v.pos, true);
          }
        }
      }
      if (z->keepout_pour) {
        for (const auto& pz : board.zones) {
          if (pz.rule_area) continue;
          for (const auto& [layer, ring] : pz.fills) {
            if (!(z->copper & model::layer_bit(layer))) continue;
            for (const auto& pt : ring) {
              if (geom::point_in_polygon(pt, poly)) {
                const std::string nm = pz.net > 0 ? board.nets[static_cast<std::size_t>(pz.net)].name : "zone";
                add(3, "Never Put Copper Under an Antenna", "error", nm, "copper pour fill intrudes into keep-out rule area", pt, true);
                break;
              }
            }
          }
        }
      }
    }
  }

  // ---- Rule 4 (#104): Power Trace Width & Via Capacity ----
  {
    const double oz = passes::board_copper_oz(board, 0);
    const Coord floor_w = mm_to_nm(opt.min_power_width_mm);
    std::set<model::NetId> thin_flagged;
    for (const auto& t : board.tracks) {
      if (t.net <= 0) continue;
      const std::string& nm = board.nets[static_cast<std::size_t>(t.net)].name;
      const auto cit = opt.net_currents.find(t.net);
      const bool is_pwr = cit != opt.net_currents.end() || crules::power_like_name(nm);
      if (!is_pwr) continue;
      if (dist_nm(t.a, t.b) < 800'000) continue;  // allow short pad escape necks
      const Coord req_w = cit != opt.net_currents.end()
                              ? passes::ipc2221_trace_width(cit->second, oz, 10.0, t.layer > 0 && t.layer < board.copper_count() - 1)
                              : floor_w;
      if (t.width * 100 < req_w * 95 && thin_flagged.insert(t.net).second) {
        add(4, "Never Starve a Power Trace or Via", "warning", nm,
            "power track width " + std::to_string(nm_to_mm(t.width)) + " mm is below target " + std::to_string(nm_to_mm(req_w)) + " mm",
            t.a, true);
      }
    }
    for (const auto& [nid, amps] : opt.net_currents) {
      if (amps <= opt.via_current_a) continue;
      const int need = static_cast<int>(std::ceil(amps / opt.via_current_a));
      std::vector<model::Via> nvs;
      for (const auto& v : board.vias)
        if (v.net == nid) nvs.push_back(v);
      std::vector<bool> used(nvs.size(), false);
      for (std::size_t i = 0; i < nvs.size(); ++i) {
        if (used[i]) continue;
        used[i] = true;
        int cnt = 1;
        for (std::size_t j = i + 1; j < nvs.size(); ++j) {
          if (!used[j] && dist_nm(nvs[i].pos, nvs[j].pos) <= 2'000'000.0) {
            used[j] = true;
            ++cnt;
          }
        }
        if (cnt < need) {
          add(4, "Never Starve a Power Trace or Via", "warning", board.nets[static_cast<std::size_t>(nid)].name,
              "power transition has " + std::to_string(cnt) + " via(s), needs " + std::to_string(need) + " parallel vias for " +
                  std::to_string(amps) + " A",
              nvs[i].pos, true);
        }
      }
    }
  }

  // ---- Rule 5 (#105): Differential Pairs ----
  {
    bool has_gnd_net = false;
    for (std::size_t ni = 1; ni < board.nets.size(); ++ni)
      if (crules::ground_like_name(board.nets[ni].name)) {
        has_gnd_net = true;
        break;
      }
    std::vector<geom::Point> gnd_ties;
    if (has_gnd_net && opt.diff_return_via_max_mm > 0.0) {
      for (const auto& v : board.vias)
        if (v.net > 0 && crules::ground_like_name(board.nets[static_cast<std::size_t>(v.net)].name)) gnd_ties.push_back(v.pos);
      if (board.copper_count() > 1) {
        for (const auto& p : board.pads)
          if (p.net > 0 && (p.type == model::PadType::ThruHole || p.drill_x > 0) && (p.copper & all_copper) == all_copper &&
              crules::ground_like_name(board.nets[static_cast<std::size_t>(p.net)].name))
            gnd_ties.push_back(p.pos);
      }
    }
    const double max_ret_nm = static_cast<double>(mm_to_nm(opt.diff_return_via_max_mm));

    for (const auto& [na, nb] : pairs) {
      const auto pr = route::pair_rule(board, rules, re, na, nb);
      const auto st = route::measure_pair(board.tracks, board.vias, na, nb, route::coupled_threshold(pr));
      const auto stubs = route::find_pair_stubs(board, {}, {}, na, nb);
      const std::string label = board.nets[static_cast<std::size_t>(na)].name + "/" + board.nets[static_cast<std::size_t>(nb)].name;
      if (!stubs.empty()) {
        add(5, "Never Route Differential Pairs Like Ordinary Traces", "error", label,
            std::to_string(stubs.size()) + " dangling stub(s) detected on differential pair", stubs.front().tip, true);
      }
      if (st.length_a + st.length_b > 0) {
        if (st.skew() > static_cast<double>(mm_to_nm(opt.diff_max_skew_mm))) {
          add(5, "Never Route Differential Pairs Like Ordinary Traces", "warning", label,
              "intra-pair skew " + std::to_string(st.skew() / 1e6) + " mm exceeds " + std::to_string(opt.diff_max_skew_mm) + " mm");
        }
        if (st.coupled_share() < opt.diff_min_coupled_share) {
          add(5, "Never Route Differential Pairs Like Ordinary Traces", "warning", label,
              "differential pair coupled share is " + std::to_string(static_cast<int>(std::llround(st.coupled_share() * 100.0))) + "% (< " +
                  std::to_string(static_cast<int>(std::llround(opt.diff_min_coupled_share * 100.0))) + "%)");
        }
      }
      std::vector<model::Via> vias_a, vias_b;
      for (const auto& v : board.vias) {
        if (v.net == na) vias_a.push_back(v);
        else if (v.net == nb) vias_b.push_back(v);
      }
      if (vias_a.size() != vias_b.size()) {
        add(5, "Never Route Differential Pairs Like Ordinary Traces", "warning", label,
            "differential pair has asymmetric layer transitions (" + std::to_string(vias_a.size()) + " vs " +
                std::to_string(vias_b.size()) + " vias)");
      }
      if (has_gnd_net && opt.diff_return_via_max_mm > 0.0) {
        auto check_ret = [&](const std::vector<model::Via>& vs) {
          for (const auto& v : vs) {
            bool near = false;
            for (const auto& gp : gnd_ties) {
              if (dist_nm(v.pos, gp) <= max_ret_nm) {
                near = true;
                break;
              }
            }
            if (!near) {
              add(5, "Never Route Differential Pairs Like Ordinary Traces", "warning", label,
                  "differential pair layer-transition via has no GND return via within " +
                      std::to_string(opt.diff_return_via_max_mm) + " mm",
                  v.pos, true);
            }
          }
        };
        check_ret(vias_a);
        check_ret(vias_b);
      }
    }
  }

  // ---- Rule 6 (#106): Switching Regulator Hot Loop ----
  for (std::size_t ni = 1; ni < board.nets.size(); ++ni) {
    const auto nid = static_cast<model::NetId>(ni);
    const std::string& nm = board.nets[ni].name;
    if (!is_switching_net_name(nm)) continue;
    bool has_ic = false, has_l = false;
    Coord x0 = std::numeric_limits<Coord>::max(), y0 = std::numeric_limits<Coord>::max();
    Coord x1 = std::numeric_limits<Coord>::min(), y1 = std::numeric_limits<Coord>::min();
    for (const auto& p : board.pads) {
      if (p.net != nid || p.footprint < 0) continue;
      const std::string rl = crules::ref_letters(board.footprints[static_cast<std::size_t>(p.footprint)].reference);
      if (rl == "U" || rl == "IC") has_ic = true;
      if (rl == "L") has_l = true;
      x0 = std::min(x0, p.pos.x);
      y0 = std::min(y0, p.pos.y);
      x1 = std::max(x1, p.pos.x);
      y1 = std::max(y1, p.pos.y);
    }
    if (!has_ic || !has_l) continue;
    int sw_vias = 0;
    for (const auto& v : board.vias)
      if (v.net == nid) ++sw_vias;
    if (sw_vias > 0) {
      add(6, "Never Ignore the Switching Regulator Hot Loop", "warning", nm,
          "switching hot-loop node changes layers through " + std::to_string(sw_vias) + " via(s); keep hot loop on one layer");
    }
    const double area_mm2 = (static_cast<double>(x1 - x0) / 1e6) * (static_cast<double>(y1 - y0) / 1e6);
    if (area_mm2 > opt.hot_loop_max_area_mm2) {
      add(6, "Never Ignore the Switching Regulator Hot Loop", "warning", nm,
          "switching hot-loop bounding area " + std::to_string(static_cast<int>(std::llround(area_mm2))) + " mm^2 exceeds " +
              std::to_string(static_cast<int>(std::llround(opt.hot_loop_max_area_mm2))) + " mm^2");
    }
  }

  // ---- Rule 7 (#107): Ground Stitching Vias ----
  {
    std::set<int> gnd_zone_layers;
    for (const auto& z : board.zones) {
      if (z.rule_area || z.net <= 0) continue;
      if (!crules::ground_like_name(board.nets[static_cast<std::size_t>(z.net)].name)) continue;
      for (int l = 0; l < board.copper_count(); ++l)
        if (z.copper & model::layer_bit(l)) gnd_zone_layers.insert(l);
    }
    if (gnd_zone_layers.size() >= 2) {
      int gnd_vias = 0;
      for (const auto& v : board.vias)
        if (v.net > 0 && crules::ground_like_name(board.nets[static_cast<std::size_t>(v.net)].name)) ++gnd_vias;
      const auto eb = board.edge_bbox();
      const double perim_mm = !eb.empty() ? 2.0 * (nm_to_mm(eb.x1 - eb.x0) + nm_to_mm(eb.y1 - eb.y0)) : 0.0;
      if (gnd_vias == 0) {
        add(7, "Never Leave the Board Without Stitching Vias", "warning", "GND",
            "multi-layer GND planes present with 0 ground stitching vias");
      } else if (perim_mm > 0.0 && (perim_mm / static_cast<double>(gnd_vias)) > opt.max_stitch_pitch_mm) {
        add(7, "Never Leave the Board Without Stitching Vias", "warning", "GND",
            "sparse ground stitching (" + std::to_string(gnd_vias) + " GND vias for " +
                std::to_string(static_cast<int>(std::llround(perim_mm))) + " mm board perimeter)");
      }
    }
  }

  // ---- Rule 8 (#108): High-Speed Traces Near Board Edge (4-5H Rule) ----
  {
    Coord h_5 = 0;
    if (board.stackup.present && board.copper_count() >= 2) {
      const auto dg = board.stackup.between(0, 1);
      if (dg.complete && dg.thickness > 0) h_5 = 5 * dg.thickness;
    }
    const Coord setback = std::max(mm_to_nm(opt.hs_edge_setback_mm), h_5);
    std::vector<std::pair<geom::Point, geom::Point>> edges;
    for (const auto& g : board.graphics) {
      if (g.layer == "Edge.Cuts" && g.kind == model::Graphic::Kind::Line) edges.emplace_back(g.a, g.b);
    }
    if (!edges.empty() && setback > 0) {
      std::set<model::NetId> edge_flagged;
      for (const auto& t : board.tracks) {
        if (t.net <= 0) continue;
        const bool outer = t.layer == 0 || t.layer == board.copper_count() - 1;
        if (!outer) continue;
        const std::string& nm = board.nets[static_cast<std::size_t>(t.net)].name;
        if (!pair_net_set.count(t.net) && !is_high_speed_name(nm)) continue;
        const geom::Point mid{(t.a.x + t.b.x) / 2, (t.a.y + t.b.y) / 2};
        long double min_d = std::numeric_limits<long double>::max();
        for (const auto& [ea, eb] : edges) {
          min_d = std::min(min_d, geom::point_seg_dist(t.a, ea, eb));
          min_d = std::min(min_d, geom::point_seg_dist(t.b, ea, eb));
          min_d = std::min(min_d, geom::point_seg_dist(mid, ea, eb));
        }
        if (min_d < static_cast<long double>(setback) && edge_flagged.insert(t.net).second) {
          add(8, "Never Run High-Speed Traces Near the Board Edge", "warning", nm,
              "outer-layer high-speed trace is " + std::to_string(static_cast<double>(min_d) / 1e6) +
                  " mm from Edge.Cuts (5H setback " + std::to_string(nm_to_mm(setback)) + " mm)",
              mid, true);
        }
      }
    }
  }

  // ---- Rule 9 (#109): Exposed Thermal Pads ----
  for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
    if (!pad_is_thermal[pi]) continue;
    ++rep.thermal_pads_found;
    const auto& pad = board.pads[pi];
    int tvias = 0;
    for (const auto& v : board.vias) {
      if ((v.net == pad.net || pad.net == 0 || v.net == 0) && point_in_pad_bbox(v.pos, pad)) ++tvias;
    }
    if (tvias > 0) ++rep.thermal_pads_with_vias;
    if (tvias < opt.thermal_min_vias) {
      const auto& fp = board.footprints[static_cast<std::size_t>(pad.footprint)];
      add(9, "Never Skip a Thermal Path for Hot Components", "warning", fp.reference + "." + pad.number,
          "exposed thermal pad has " + std::to_string(tvias) + " via(s), recommended >= " + std::to_string(opt.thermal_min_vias),
          pad.pos, true);
    }
  }

  // ---- Rule 10 (#110): Test Point Coverage ----
  {
    std::map<model::NetId, bool> has_tp_or_tht;
    std::map<model::NetId, bool> all_leadless_smd;
    std::map<model::NetId, int> net_pad_cnt;
    for (const auto& p : board.pads) {
      if (p.net <= 0) continue;
      ++net_pad_cnt[p.net];
      if (!all_leadless_smd.count(p.net)) all_leadless_smd[p.net] = true;
      if ((p.copper & all_copper) == all_copper && board.copper_count() > 1) has_tp_or_tht[p.net] = true;
      if (p.footprint >= 0) {
        const auto& fp = board.footprints[static_cast<std::size_t>(p.footprint)];
        const std::string rl = crules::ref_letters(fp.reference);
        if (rl == "TP" || contains_ci(fp.lib_id, "TestPoint") || contains_ci(fp.lib_id, "Test_Point")) has_tp_or_tht[p.net] = true;
        if (!is_leadless_package(fp) || p.type != model::PadType::Smd) all_leadless_smd[p.net] = false;
      } else {
        all_leadless_smd[p.net] = false;
      }
    }
    for (std::size_t ni = 1; ni < board.nets.size(); ++ni) {
      const auto nid = static_cast<model::NetId>(ni);
      if (net_pad_cnt[nid] < 2) continue;
      const std::string& nm = board.nets[ni].name;
      const bool needs_tp = crules::power_like_name(nm) || is_debug_or_bus_name(nm) || all_leadless_smd[nid];
      if (!needs_tp) continue;
      ++rep.test_point_nets_checked;
      if (has_tp_or_tht[nid]) {
        ++rep.test_point_nets_covered;
      } else {
        add(10, "Never Design a Board Without Test Points", "warning", nm,
            "power/debug/bus or leadless-package net has no accessible test point or THT pad");
      }
    }
  }

  // ---- Rule 11 (#111): Via-in-Pad (VIPPO) Fab Cost ----
  for (const auto& v : board.vias) {
    for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
      if (pad_is_thermal[pi]) continue;  // Rule 9 explicit exception
      const auto& pad = board.pads[pi];
      if (pad.type != model::PadType::Smd) continue;
      const bool shared_layer = (pad.copper & model::layer_bit(v.layer_top)) || (pad.copper & model::layer_bit(v.layer_bottom));
      if (!shared_layer || !point_in_pad_bbox(v.pos, pad)) continue;
      ++rep.vippo_count;
      const std::string fp_ref = pad.footprint >= 0 ? board.footprints[static_cast<std::size_t>(pad.footprint)].reference : "?";
      add(11, "Never Use Via-in-Pad Without Knowing the Cost", "warning", fp_ref + "." + pad.number,
          "via placed inside SMD pad requires epoxy-filled & copper-capped vias (VIPPO fab cost)", v.pos, true);
      break;
    }
  }

  return rep;
}

nlohmann::json layout_audit_json(const LayoutAuditReport& rep) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& f : rep.findings) {
    nlohmann::json item = {
        {"rule", f.rule_number},
        {"rule_name", f.rule_name},
        {"severity", f.severity},
        {"target", f.target},
        {"message", f.message},
    };
    if (f.has_pos) item["pos_mm"] = {nm_to_mm(f.pos.x), nm_to_mm(f.pos.y)};
    arr.push_back(std::move(item));
  }
  nlohmann::json by_rule = nlohmann::json::object();
  for (const auto& [r, c] : rep.counts_by_rule) by_rule[std::to_string(r)] = c;
  return {
      {"findings_count", rep.findings.size()},
      {"counts_by_rule", std::move(by_rule)},
      {"test_point_nets_checked", rep.test_point_nets_checked},
      {"test_point_nets_covered", rep.test_point_nets_covered},
      {"vippo_count", rep.vippo_count},
      {"thermal_pads_found", rep.thermal_pads_found},
      {"thermal_pads_with_vias", rep.thermal_pads_with_vias},
      {"findings", std::move(arr)},
  };
}

}  // namespace tmk::analysis
