// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/power_integrity.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <stdexcept>
#include <vector>

#include "route/obstacles.hpp"

namespace tmk::passes {
namespace {

double dist_pt(model::Point a, model::Point b) {
  return std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
}

}  // namespace

NetCurrentSpec parse_net_current_spec(const std::string& spec) {
  const auto eq = spec.rfind('=');
  if (eq == std::string::npos || eq == 0 || eq + 1 == spec.size()) {
    throw std::invalid_argument("--net-current: expected PATTERN=AMPS, got '" + spec + "'");
  }
  const std::string pat = spec.substr(0, eq);
  const std::string val = spec.substr(eq + 1);
  char* end = nullptr;
  const double amps = std::strtod(val.c_str(), &end);
  if (end == val.c_str() || *end != '\0' || !std::isfinite(amps) || !(amps > 0.0) || amps > 1000.0) {
    throw std::invalid_argument("--net-current: bad current in '" + spec + "' (expected > 0 A)");
  }
  return {pat, amps};
}

Coord ipc2221_trace_width(double current_a, double copper_oz, double temp_rise_c, bool internal_layer) {
  if (!(current_a > 0.0) || !(copper_oz > 0.0) || !(temp_rise_c > 0.0)) return 0;
  // IPC-2221 Section 6.2: I = k * (dT^0.44) * (A^0.725), A in mil^2.
  const double k = internal_layer ? 0.024 : 0.048;
  const double area_mil2 = std::pow(current_a / (k * std::pow(temp_rise_c, 0.44)), 1.0 / 0.725);
  const double width_mil = area_mil2 / (copper_oz * 1.378);
  const Coord nm = mm_to_nm(width_mil * 0.0254);
  return std::max<Coord>(1'000, ((nm + 999) / 1'000) * 1'000);  // round up to 1 um
}

double board_copper_oz(const model::Board& board, int copper_layer) {
  if (!board.stackup.present) return 1.0;
  const Coord th = board.stackup.copper_thickness(copper_layer);
  if (th <= 0) return 1.0;
  return static_cast<double>(th) / 35'000.0;  // 35 um == 1 oz/ft^2
}

PowerViaResult add_power_via_arrays(const model::Board& board, const model::DesignRules& rules,
                                    const std::map<model::NetId, double>& net_currents,
                                    std::vector<model::Track>& tracks, std::vector<model::Via>& vias,
                                    const PowerViaOptions& opt) {
  PowerViaResult res;
  if (net_currents.empty() || !(opt.via_current_a > 0.0) || board.copper_count() < 2) return res;

  model::Board w = board;
  route::Obstacles obs(w, rules);
  obs.set_soft_zones(opt.soft_zones);
  for (const auto& t : tracks) {
    w.tracks.push_back(t);
    obs.add_track(static_cast<int>(w.tracks.size()) - 1, 0);
  }
  for (const auto& v : vias) {
    w.vias.push_back(v);
    obs.add_via(static_cast<int>(w.vias.size()) - 1, 0);
  }

  constexpr int kDx[8] = {1, 1, 0, -1, -1, -1, 0, 1};
  constexpr int kDy[8] = {0, 1, 1, 1, 0, -1, -1, -1};

  for (const auto& [net, amps] : net_currents) {
    if (net <= 0 || amps <= opt.via_current_a) continue;
    const int need = std::min(opt.max_vias_per_site, static_cast<int>(std::ceil(amps / opt.via_current_a)));
    if (need <= 1) continue;

    std::vector<model::Via> net_vias;
    for (const auto& v : board.vias)
      if (v.net == net) net_vias.push_back(v);
    for (const auto& v : vias)
      if (v.net == net) net_vias.push_back(v);
    if (net_vias.empty()) continue;

    const auto& nc = rules.class_for(board.nets[static_cast<std::size_t>(net)].name);
    const Coord clear = std::max<Coord>(nc.clearance, rules.minimums.clearance);
    const Coord stub_w = std::max<Coord>(nc.track_width > 0 ? nc.track_width : 200'000, net_vias.front().size / 2);

    // Greedy clustering by proximity.
    std::vector<bool> used(net_vias.size(), false);
    for (std::size_t i = 0; i < net_vias.size(); ++i) {
      if (used[i]) continue;
      used[i] = true;
      int count = 1;
      for (std::size_t j = i + 1; j < net_vias.size(); ++j) {
        if (!used[j] && dist_pt(net_vias[i].pos, net_vias[j].pos) <= static_cast<double>(opt.cluster_radius)) {
          used[j] = true;
          ++count;
        }
      }
      ++res.sites_checked;
      if (count >= need) continue;

      const model::Via anchor = net_vias[i];
      const Coord pitch = anchor.size + clear + 50'000;
      const int max_rings = std::max(1, static_cast<int>(opt.search_radius / std::max<Coord>(1, pitch)));
      int added_here = 0;

      for (int ring = 1; ring <= max_rings && count < need; ++ring) {
        for (int dir = 0; dir < 8 && count < need; ++dir) {
          const Coord step = static_cast<Coord>(ring) * pitch;
          const Coord dx = (dir % 2 == 0) ? kDx[dir] * step : static_cast<Coord>(std::llround(static_cast<double>(kDx[dir] * step) * 0.70710678));
          const Coord dy = (dir % 2 == 0) ? kDy[dir] * step : static_cast<Coord>(std::llround(static_cast<double>(kDy[dir] * step) * 0.70710678));
          const model::Point cand{anchor.pos.x + dx, anchor.pos.y + dy};
          if (dist_pt(anchor.pos, cand) > static_cast<double>(opt.search_radius)) continue;

          bool via_legal = false;
          if (anchor.type == model::ViaType::Through) {
            via_legal = obs.via_ok(cand, anchor.size, anchor.drill, net, 0);
          } else {
            via_legal = obs.via_state_span(cand, anchor.size, anchor.drill, net, 0, false, nullptr,
                                           anchor.layer_top, anchor.layer_bottom, anchor.type) == 0;
          }
          if (!via_legal) continue;

          // Verify connecting copper stubs on both top and bottom layers of the via span.
          if (!obs.segment_ok(anchor.pos, cand, anchor.layer_top, stub_w, net)) continue;
          if (anchor.layer_bottom != anchor.layer_top && !obs.segment_ok(anchor.pos, cand, anchor.layer_bottom, stub_w, net)) continue;

          model::Via nv = anchor;
          nv.pos = cand;
          nv.locked = false;
          nv.node = sexpr::kNoNode;
          w.vias.push_back(nv);
          obs.add_via(static_cast<int>(w.vias.size()) - 1, 0);
          vias.push_back(nv);
          ++res.vias_added;

          auto add_stub = [&](int layer) {
            model::Track st;
            st.a = anchor.pos;
            st.b = cand;
            st.width = stub_w;
            st.layer = layer;
            st.net = net;
            w.tracks.push_back(st);
            obs.add_track(static_cast<int>(w.tracks.size()) - 1, 0);
            tracks.push_back(st);
            ++res.stubs_added;
          };
          add_stub(anchor.layer_top);
          if (anchor.layer_bottom != anchor.layer_top) add_stub(anchor.layer_bottom);
          ++count;
          ++added_here;
        }
      }
      if (added_here > 0) ++res.sites_augmented;
      if (count < need) ++res.sites_short;
    }
  }
  return res;
}

}  // namespace tmk::passes
