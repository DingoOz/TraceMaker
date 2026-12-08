// SPDX-License-Identifier: GPL-3.0-or-later
#include "route/xsignal.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <stdexcept>
#include <unordered_map>

#include "route/bus.hpp"

namespace tmk::route {
namespace {

using model::Board;
using model::NetId;

std::string upper_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  return out;
}

std::string ref_prefix(std::string_view ref) {
  std::string p;
  for (char c : ref) {
    const unsigned char uc = static_cast<unsigned char>(c);
    if (std::isalpha(uc)) p.push_back(static_cast<char>(std::toupper(uc)));
    else break;
  }
  return p;
}

// Conservative ground/supply name check so decoupling caps and pull-ups/pull-downs to rails are never
// misclassified as series signal passives.
bool is_power_or_ground_name(std::string_view raw) {
  // Strip KiCad sheet path prefix ("/POWER/+3V3" -> "+3V3").
  const std::size_t slash = raw.rfind('/');
  const std::string s = upper_ascii(slash == std::string_view::npos ? raw : raw.substr(slash + 1));
  if (s.empty()) return true;
  if (s[0] == '+' || s[0] == '-') return true;
  auto starts = [&](std::string_view p) { return s.rfind(p, 0) == 0; };
  if (starts("GND") || starts("AGND") || starts("DGND") || starts("PGND") || starts("SGND") || starts("CHASSIS") ||
      starts("EARTH") || starts("VSS") || starts("AVSS") || starts("DVSS"))
    return true;
  if (starts("VCC") || starts("VDD") || starts("AVCC") || starts("DVCC") || starts("AVDD") || starts("DVDD") ||
      starts("VBUS") || starts("VIN") || starts("VOUT") || starts("VBAT") || starts("VSYS") || starts("VREF") ||
      starts("AREF") || starts("VCORE") || starts("VREG") || starts("PWR"))
    return true;
  // Common rail shorthands like 3V3, 5V, 1V8, 12V, 3.3V.
  if (std::isdigit(static_cast<unsigned char>(s[0]))) {
    for (std::size_t i = 1; i < s.size(); ++i)
      if (s[i] == 'V') return true;
  }
  return false;
}

std::string pad_label(const Board& b, int pad_idx) {
  if (pad_idx < 0 || static_cast<std::size_t>(pad_idx) >= b.pads.size()) return "?";
  const auto& p = b.pads[static_cast<std::size_t>(pad_idx)];
  const std::string ref = (p.footprint >= 0 && static_cast<std::size_t>(p.footprint) < b.footprints.size())
                              ? b.footprints[static_cast<std::size_t>(p.footprint)].reference
                              : "?";
  return ref + "." + p.number;
}

Coord pad_dist(const Board& b, int pa, int pb) {
  const auto& a = b.pads[static_cast<std::size_t>(pa)].pos;
  const auto& e = b.pads[static_cast<std::size_t>(pb)].pos;
  return static_cast<Coord>(std::llround(std::hypot(static_cast<double>(e.x - a.x), static_cast<double>(e.y - a.y))));
}

// Returns the two distinct electrical pad indices of a two-pad footprint, or {-1, -1}.
std::pair<int, int> two_electrical_pads(const Board& b, int fp_idx) {
  if (fp_idx < 0 || static_cast<std::size_t>(fp_idx) >= b.footprints.size()) return {-1, -1};
  const auto& fp = b.footprints[static_cast<std::size_t>(fp_idx)];
  int p0 = -1, p1 = -1;
  int count = 0;
  for (int pi : fp.pads) {
    const auto& p = b.pads[static_cast<std::size_t>(pi)];
    if (p.type == model::PadType::NpThruHole || p.copper == 0) continue;
    if (count == 0) p0 = pi;
    else if (count == 1) p1 = pi;
    ++count;
    if (count > 2) return {-1, -1};
  }
  if (count != 2) return {-1, -1};
  return {p0, p1};
}

struct PassiveEdge {
  int fp = -1;
  int pad_a = -1;
  int pad_b = -1;
  NetId net_a = 0;
  NetId net_b = 0;
  Coord body_len = 0;
};

struct SeriesGraph {
  std::vector<std::uint8_t> is_passive_fp;
  std::vector<PassiveEdge> edges;
  std::vector<std::vector<int>> net_to_edges;   // net -> indices into `edges`
  std::vector<std::vector<int>> net_endpoints;  // net -> non-passive pad indices on that net
};

SeriesGraph build_series_graph(const Board& b, const XSignalOptions& opt) {
  SeriesGraph g;
  g.is_passive_fp.assign(b.footprints.size(), 0);
  g.net_to_edges.resize(b.nets.size());
  g.net_endpoints.resize(b.nets.size());

  for (std::size_t fi = 0; fi < b.footprints.size(); ++fi) {
    if (!is_series_passive(b, static_cast<int>(fi), opt.extra_passives)) continue;
    const auto [pa, pb] = two_electrical_pads(b, static_cast<int>(fi));
    if (pa < 0 || pb < 0) continue;
    g.is_passive_fp[fi] = 1;
    const NetId na = b.pads[static_cast<std::size_t>(pa)].net;
    const NetId nb = b.pads[static_cast<std::size_t>(pb)].net;
    const int ei = static_cast<int>(g.edges.size());
    g.edges.push_back(PassiveEdge{static_cast<int>(fi), pa, pb, na, nb, pad_dist(b, pa, pb)});
    g.net_to_edges[static_cast<std::size_t>(na)].push_back(ei);
    g.net_to_edges[static_cast<std::size_t>(nb)].push_back(ei);
  }

  for (std::size_t pi = 0; pi < b.pads.size(); ++pi) {
    const auto& p = b.pads[pi];
    if (p.net <= 0 || p.copper == 0 || p.type == model::PadType::NpThruHole) continue;
    if (p.footprint >= 0 && g.is_passive_fp[static_cast<std::size_t>(p.footprint)]) continue;
    g.net_endpoints[static_cast<std::size_t>(p.net)].push_back(static_cast<int>(pi));
  }
  return g;
}

double track_len(const model::Track& t) {
  return std::hypot(static_cast<double>(t.b.x - t.a.x), static_cast<double>(t.b.y - t.a.y));
}

double arc_len(const model::ArcTrack& a) {
  // Approximate arc length via exact circular radius & angle, fallback to chord.
  const double ax = static_cast<double>(a.a.x), ay = static_cast<double>(a.a.y);
  const double mx = static_cast<double>(a.mid.x), my = static_cast<double>(a.mid.y);
  const double bx = static_cast<double>(a.b.x), by = static_cast<double>(a.b.y);
  const double d = 2.0 * (ax * (my - by) + mx * (by - ay) + bx * (ay - my));
  if (std::abs(d) < 1e-3) return std::hypot(bx - ax, by - ay);
  const double a2 = ax * ax + ay * ay, m2 = mx * mx + my * my, b2 = bx * bx + by * by;
  const double cx = (a2 * (my - by) + m2 * (by - ay) + b2 * (ay - my)) / d;
  const double cy = (a2 * (bx - mx) + m2 * (ax - bx) + b2 * (mx - ax)) / d;
  const double r = std::hypot(ax - cx, ay - cy);
  auto ang = [&](double x, double y) { return std::atan2(y - cy, x - cx); };
  double a0 = ang(ax, ay), am = ang(mx, my), a1 = ang(bx, by);
  auto norm = [](double t) {
    constexpr double kTwoPi = 6.28318530717958647692;
    while (t < 0) t += kTwoPi;
    while (t >= kTwoPi) t -= kTwoPi;
    return t;
  };
  const double span_ccw = norm(a1 - a0);
  const double mid_ccw = norm(am - a0);
  constexpr double kTwoPi = 6.28318530717958647692;
  const double sweep = mid_ccw <= span_ccw ? span_ccw : (kTwoPi - span_ccw);
  return r * sweep;
}

}  // namespace

bool is_series_passive(const Board& b, int fp_idx, const std::vector<std::string>& extra_passives) {
  const auto [pa, pb] = two_electrical_pads(b, fp_idx);
  if (pa < 0 || pb < 0) return false;
  const NetId na = b.pads[static_cast<std::size_t>(pa)].net;
  const NetId nb = b.pads[static_cast<std::size_t>(pb)].net;
  if (na <= 0 || nb <= 0 || na == nb) return false;
  if (is_power_or_ground_name(b.nets[static_cast<std::size_t>(na)].name) ||
      is_power_or_ground_name(b.nets[static_cast<std::size_t>(nb)].name))
    return false;

  const auto& fp = b.footprints[static_cast<std::size_t>(fp_idx)];
  const std::string pref = ref_prefix(fp.reference);
  if (pref == "R" || pref == "C" || pref == "L" || pref == "FB") return true;
  for (const auto& pat : extra_passives)
    if (model::pattern_match(pat, fp.reference)) return true;
  return false;
}

std::vector<XSignal> detect_xsignals(const Board& b, const XSignalOptions& opt) {
  const SeriesGraph g = build_series_graph(b, opt);
  std::vector<XSignal> out;
  if (g.edges.empty()) return out;

  const int max_hops = std::max(1, opt.max_hops);
  // DFS from every endpoint pad that sits on a net touching at least one series passive.
  for (std::size_t start_net = 1; start_net < b.nets.size(); ++start_net) {
    if (g.net_to_edges[start_net].empty()) continue;
    for (int start_pad : g.net_endpoints[start_net]) {
      std::vector<NetId> cur_nets = {static_cast<NetId>(start_net)};
      std::vector<int> cur_passives;
      std::vector<std::uint8_t> visited_net(b.nets.size(), 0);
      visited_net[start_net] = 1;

      auto dfs = [&](auto&& self, NetId cur_net, Coord body_acc) -> void {
        if (static_cast<int>(cur_passives.size()) >= max_hops) return;
        for (int ei : g.net_to_edges[static_cast<std::size_t>(cur_net)]) {
          const auto& e = g.edges[static_cast<std::size_t>(ei)];
          const NetId next_net = (e.net_a == cur_net) ? e.net_b : e.net_a;
          if (visited_net[static_cast<std::size_t>(next_net)]) continue;
          visited_net[static_cast<std::size_t>(next_net)] = 1;
          cur_nets.push_back(next_net);
          cur_passives.push_back(e.fp);
          const Coord next_body = body_acc + e.body_len;

          // Emit an xSignal for every endpoint pad on `next_net` (canonical direction start_pad < end_pad).
          for (int end_pad : g.net_endpoints[static_cast<std::size_t>(next_net)]) {
            if (start_pad < end_pad) {
              XSignal xs;
              xs.start_pad = start_pad;
              xs.end_pad = end_pad;
              xs.nets = cur_nets;
              xs.passives = cur_passives;
              xs.passive_body_length = next_body;
              xs.name = pad_label(b, start_pad) + "->" + pad_label(b, end_pad);
              out.push_back(std::move(xs));
            }
          }
          self(self, next_net, next_body);
          cur_passives.pop_back();
          cur_nets.pop_back();
          visited_net[static_cast<std::size_t>(next_net)] = 0;
        }
      };
      dfs(dfs, static_cast<NetId>(start_net), 0);
    }
  }

  std::sort(out.begin(), out.end(), [](const XSignal& x, const XSignal& y) {
    if (x.start_pad != y.start_pad) return x.start_pad < y.start_pad;
    if (x.end_pad != y.end_pad) return x.end_pad < y.end_pad;
    return x.nets < y.nets;
  });
  return out;
}

XSignalGroup xsignal_group_from_nets(const Board& b, const std::string& name,
                                     const std::vector<NetId>& seed_nets, Coord skew_limit,
                                     const XSignalOptions& opt) {
  XSignalGroup group;
  group.name = name;
  group.skew_limit = skew_limit;
  group.source = "bus";
  if (seed_nets.empty()) return group;

  const SeriesGraph g = build_series_graph(b, opt);
  bool any_stitched = false;
  std::set<NetId> consumed;

  for (NetId seed : seed_nets) {
    if (seed <= 0 || static_cast<std::size_t>(seed) >= b.nets.size()) continue;
    if (consumed.count(seed)) continue;

    // Collect the connected chain of nets reachable from `seed` across series passives.
    std::vector<NetId> chain_nets = {seed};
    std::vector<int> chain_passives;
    Coord body_len = 0;
    std::set<NetId> visited = {seed};
    std::vector<NetId> queue = {seed};
    int hops = 0;
    while (!queue.empty() && hops < std::max(1, opt.max_hops)) {
      std::vector<NetId> next_q;
      for (NetId cur : queue) {
        for (int ei : g.net_to_edges[static_cast<std::size_t>(cur)]) {
          const auto& e = g.edges[static_cast<std::size_t>(ei)];
          const NetId nxt = (e.net_a == cur) ? e.net_b : e.net_a;
          if (!visited.insert(nxt).second) continue;
          chain_nets.push_back(nxt);
          chain_passives.push_back(e.fp);
          body_len += e.body_len;
          next_q.push_back(nxt);
        }
      }
      queue = std::move(next_q);
      ++hops;
    }
    for (NetId n : chain_nets) consumed.insert(n);
    if (!chain_passives.empty()) any_stitched = true;

    XSignal xs;
    xs.name = b.nets[static_cast<std::size_t>(seed)].name;
    xs.nets = std::move(chain_nets);
    xs.passives = std::move(chain_passives);
    xs.passive_body_length = body_len;
    // Record first and last endpoint pads if available.
    if (!g.net_endpoints[static_cast<std::size_t>(xs.nets.front())].empty())
      xs.start_pad = g.net_endpoints[static_cast<std::size_t>(xs.nets.front())].front();
    if (!g.net_endpoints[static_cast<std::size_t>(xs.nets.back())].empty())
      xs.end_pad = g.net_endpoints[static_cast<std::size_t>(xs.nets.back())].back();
    group.members.push_back(std::move(xs));
  }

  if (!any_stitched) group.members.clear();
  return group;
}

XSignalGroup xsignal_group_from_option(const Board& b, const std::string& spec, Coord skew_limit,
                                       const XSignalOptions& opt) {
  const std::size_t eq = spec.find('=');
  if (eq == std::string::npos || eq == 0 || eq + 1 >= spec.size())
    throw std::runtime_error("--xsignal-group expects NAME=PATTERN, got: " + spec);
  const std::string name = spec.substr(0, eq);
  const std::string pattern = spec.substr(eq + 1);

  std::vector<NetId> matched;
  for (std::size_t n = 1; n < b.nets.size(); ++n) {
    if (bus_pattern_match(pattern, b.nets[n].name)) matched.push_back(static_cast<NetId>(n));
  }
  std::sort(matched.begin(), matched.end(), [&](NetId a, NetId c) {
    return natural_less(b.nets[static_cast<std::size_t>(a)].name, b.nets[static_cast<std::size_t>(c)].name);
  });
  if (matched.size() < 2)
    throw std::runtime_error("--xsignal-group '" + name + "' matched fewer than 2 nets for pattern '" + pattern + "'");

  // Build group even if a member has 0 passives (explicit user group), while stitching every passive chain.
  const SeriesGraph g = build_series_graph(b, opt);
  XSignalGroup group;
  group.name = name;
  group.skew_limit = skew_limit;
  group.source = "option";
  std::set<NetId> consumed;
  for (NetId seed : matched) {
    if (consumed.count(seed)) continue;
    std::vector<NetId> chain_nets = {seed};
    std::vector<int> chain_passives;
    Coord body_len = 0;
    std::set<NetId> visited = {seed};
    std::vector<NetId> queue = {seed};
    int hops = 0;
    while (!queue.empty() && hops < std::max(1, opt.max_hops)) {
      std::vector<NetId> next_q;
      for (NetId cur : queue) {
        for (int ei : g.net_to_edges[static_cast<std::size_t>(cur)]) {
          const auto& e = g.edges[static_cast<std::size_t>(ei)];
          const NetId nxt = (e.net_a == cur) ? e.net_b : e.net_a;
          if (!visited.insert(nxt).second) continue;
          chain_nets.push_back(nxt);
          chain_passives.push_back(e.fp);
          body_len += e.body_len;
          next_q.push_back(nxt);
        }
      }
      queue = std::move(next_q);
      ++hops;
    }
    for (NetId n : chain_nets) consumed.insert(n);
    XSignal xs;
    xs.name = b.nets[static_cast<std::size_t>(seed)].name;
    xs.nets = std::move(chain_nets);
    xs.passives = std::move(chain_passives);
    xs.passive_body_length = body_len;
    if (!g.net_endpoints[static_cast<std::size_t>(xs.nets.front())].empty())
      xs.start_pad = g.net_endpoints[static_cast<std::size_t>(xs.nets.front())].front();
    if (!g.net_endpoints[static_cast<std::size_t>(xs.nets.back())].empty())
      xs.end_pad = g.net_endpoints[static_cast<std::size_t>(xs.nets.back())].back();
    group.members.push_back(std::move(xs));
  }
  return group;
}

std::vector<NetId> expand_nets_across_passives(const Board& b, const std::vector<NetId>& seed_nets,
                                               const XSignalOptions& opt) {
  const SeriesGraph g = build_series_graph(b, opt);
  std::set<NetId> seeds(seed_nets.begin(), seed_nets.end());
  std::set<NetId> visited = seeds;
  std::vector<NetId> queue(seeds.begin(), seeds.end());
  int hops = 0;
  while (!queue.empty() && hops < std::max(1, opt.max_hops)) {
    std::vector<NetId> next_q;
    for (NetId cur : queue) {
      if (cur <= 0 || static_cast<std::size_t>(cur) >= g.net_to_edges.size()) continue;
      for (int ei : g.net_to_edges[static_cast<std::size_t>(cur)]) {
        const auto& e = g.edges[static_cast<std::size_t>(ei)];
        const NetId nxt = (e.net_a == cur) ? e.net_b : e.net_a;
        if (visited.insert(nxt).second) next_q.push_back(nxt);
      }
    }
    queue = std::move(next_q);
    ++hops;
  }
  std::vector<NetId> extra;
  for (NetId n : visited)
    if (!seeds.count(n)) extra.push_back(n);
  return extra;
}

XSignalGroupStats measure_xsignal_group(const Board& b, const drc::ViaHeights& vh,
                                        const std::vector<model::Track>& tracks,
                                        const std::vector<model::ArcTrack>& arcs,
                                        const std::vector<model::Via>& vias,
                                        const std::vector<std::uint8_t>& net_routed,
                                        const XSignalGroup& g, bool include_passive_body) {
  XSignalGroupStats stats;
  stats.name = g.name;
  stats.skew_limit = g.skew_limit;

  // Pre-group tracks, arcs, vias by net for O(1) lookup.
  std::unordered_map<NetId, double> tlen;
  std::unordered_map<NetId, int> vcnt;
  for (const auto& t : tracks) tlen[t.net] += track_len(t);
  for (const auto& a : arcs) tlen[a.net] += arc_len(a);
  for (const auto& v : vias) ++vcnt[v.net];

  for (const auto& xs : g.members) {
    XSignalMemberStats ms;
    ms.name = xs.name;
    ms.nets = xs.nets;
    ms.passives = xs.passives;
    ms.routed = !xs.nets.empty();
    for (NetId n : xs.nets) {
      if (n <= 0 || static_cast<std::size_t>(n) >= net_routed.size() || !net_routed[static_cast<std::size_t>(n)])
        ms.routed = false;
      ms.track_length += tlen[n];
      ms.via_length += net_via_length(b, vh, n, tracks, arcs, vias);
      ms.vias += vcnt[n];
    }
    ms.passive_length = include_passive_body ? static_cast<double>(xs.passive_body_length) : 0.0;
    ms.total_length = ms.track_length + ms.via_length + ms.passive_length;
    if (ms.routed) {
      stats.length_min = stats.routed ? std::min(stats.length_min, ms.total_length) : ms.total_length;
      stats.length_max = stats.routed ? std::max(stats.length_max, ms.total_length) : ms.total_length;
      ++stats.routed;
    }
    stats.members.push_back(std::move(ms));
  }
  return stats;
}

}  // namespace tmk::route
