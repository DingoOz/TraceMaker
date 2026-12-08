// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/pin_swap.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

#include "geom/shape.hpp"

namespace tmk::passes {
namespace {

using geom::Point;
using model::Board;
using model::NetId;

std::string trim(std::string_view s) {
  std::size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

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

bool is_polarized_pin(const model::Pad& p) {
  const std::string fn = upper_ascii(p.pinfunction);
  if (fn == "+" || fn == "-" || fn == "A" || fn == "K" || fn == "ANODE" || fn == "CATHODE" || fn == "POS" ||
      fn == "NEG" || fn == "VCC" || fn == "GND")
    return true;
  const std::string num = upper_ascii(p.number);
  if (num == "+" || num == "-" || num == "A" || num == "K") return true;
  return false;
}

// Strict proper segment intersection (excluding shared endpoints).
bool proper_intersect(Point a, Point b, Point c, Point d) {
  if (a == c || a == d || b == c || b == d) return false;
  if (std::max(a.x, b.x) < std::min(c.x, d.x) || std::max(c.x, d.x) < std::min(a.x, b.x)) return false;
  if (std::max(a.y, b.y) < std::min(c.y, d.y) || std::max(c.y, d.y) < std::min(a.y, b.y)) return false;
  auto orient = [](Point p, Point q, Point r) -> int {
    const long double v = static_cast<long double>(q.x - p.x) * static_cast<long double>(r.y - p.y) -
                          static_cast<long double>(q.y - p.y) * static_cast<long double>(r.x - p.x);
    return v > 0.0L ? 1 : (v < 0.0L ? -1 : 0);
  };
  const int o1 = orient(a, b, c), o2 = orient(a, b, d);
  const int o3 = orient(c, d, a), o4 = orient(c, d, b);
  return (o1 * o2 < 0) && (o3 * o4 < 0);
}

struct RatsnestEdge {
  NetId net = 0;
  Point a{}, b{};
  double len = 0;
};

// Computes Prim MST edges for a single net's pads.
void net_mst_edges(const Board& b, NetId net, const std::vector<int>& pads, std::vector<RatsnestEdge>& out) {
  const std::size_t n = pads.size();
  if (n < 2) return;
  if (n == 2) {
    const Point pa = b.pads[static_cast<std::size_t>(pads[0])].pos;
    const Point pb = b.pads[static_cast<std::size_t>(pads[1])].pos;
    out.push_back(RatsnestEdge{net, pa, pb, std::hypot(static_cast<double>(pb.x - pa.x), static_cast<double>(pb.y - pa.y))});
    return;
  }
  std::vector<std::uint8_t> in_tree(n, 0);
  std::vector<double> best_d(n, 1e30);
  std::vector<std::size_t> parent(n, 0);
  in_tree[0] = 1;
  auto dist_p = [&](std::size_t i, std::size_t j) {
    const Point pa = b.pads[static_cast<std::size_t>(pads[i])].pos;
    const Point pb = b.pads[static_cast<std::size_t>(pads[j])].pos;
    return std::hypot(static_cast<double>(pb.x - pa.x), static_cast<double>(pb.y - pa.y));
  };
  for (std::size_t j = 1; j < n; ++j) best_d[j] = dist_p(0, j);
  for (std::size_t step = 1; step < n; ++step) {
    std::size_t u = 0;
    double bd = 1e30;
    for (std::size_t j = 1; j < n; ++j) {
      if (!in_tree[j] && best_d[j] < bd) {
        bd = best_d[j];
        u = j;
      }
    }
    if (u == 0) break;
    in_tree[u] = 1;
    const Point pa = b.pads[static_cast<std::size_t>(pads[parent[u]])].pos;
    const Point pb = b.pads[static_cast<std::size_t>(pads[u])].pos;
    out.push_back(RatsnestEdge{net, pa, pb, bd});
    for (std::size_t j = 1; j < n; ++j) {
      if (in_tree[j]) continue;
      const double d = dist_p(u, j);
      if (d < best_d[j]) {
        best_d[j] = d;
        parent[j] = u;
      }
    }
  }
}

struct RatsnestMetrics {
  long crossings = 0;
  double wirelength_nm = 0;
};

RatsnestMetrics evaluate_ratsnest(const Board& b, const std::vector<std::vector<int>>& pads_by_net) {
  std::vector<RatsnestEdge> edges;
  edges.reserve(b.pads.size());
  for (std::size_t n = 1; n < pads_by_net.size(); ++n) {
    if (pads_by_net[n].size() >= 2 && pads_by_net[n].size() <= 32)  // skip giant power/GND nets in crossing score
      net_mst_edges(b, static_cast<NetId>(n), pads_by_net[n], edges);
  }
  RatsnestMetrics m;
  for (const auto& e : edges) m.wirelength_nm += e.len;
  for (std::size_t i = 0; i < edges.size(); ++i)
    for (std::size_t j = i + 1; j < edges.size(); ++j)
      if (edges[i].net != edges[j].net && proper_intersect(edges[i].a, edges[i].b, edges[j].a, edges[j].b))
        ++m.crossings;
  return m;
}

// Pads that already touch pre-routed tracks, arcs, or vias must not be swapped.
std::vector<std::uint8_t> find_locked_pads(const Board& b) {
  std::vector<std::uint8_t> locked(b.pads.size(), 0);
  if (b.tracks.empty() && b.arcs.empty() && b.vias.empty()) return locked;
  for (std::size_t pi = 0; pi < b.pads.size(); ++pi) {
    const auto& p = b.pads[pi];
    if (p.net <= 0) continue;
    const Coord rad = std::max(p.size_x, p.size_y) / 2 + 50'000;
    auto near = [&](Point q) { return std::llabs(q.x - p.pos.x) <= rad && std::llabs(q.y - p.pos.y) <= rad; };
    for (const auto& t : b.tracks) {
      if (t.net == p.net && (p.copper & model::layer_bit(t.layer)) && (near(t.a) || near(t.b))) {
        locked[pi] = 1;
        break;
      }
    }
    if (locked[pi]) continue;
    for (const auto& a : b.arcs) {
      if (a.net == p.net && (p.copper & model::layer_bit(a.layer)) && (near(a.a) || near(a.b))) {
        locked[pi] = 1;
        break;
      }
    }
    if (locked[pi]) continue;
    for (const auto& v : b.vias) {
      if (v.net == p.net && near(v.pos)) {
        locked[pi] = 1;
        break;
      }
    }
  }
  return locked;
}

}  // namespace

SwapGroup parse_swap_group_spec(const std::string& spec) {
  const std::size_t colon = spec.find(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= spec.size())
    throw std::runtime_error("--swap-pins expects REF:P1,P2[,P3...], got: " + spec);
  SwapGroup g;
  g.footprint_ref = trim(spec.substr(0, colon));
  g.source = "option";
  std::stringstream ss(spec.substr(colon + 1));
  std::string item;
  while (std::getline(ss, item, ',')) {
    const std::string p = trim(item);
    if (!p.empty()) g.pad_numbers.push_back(p);
  }
  if (g.footprint_ref.empty() || g.pad_numbers.size() < 2)
    throw std::runtime_error("--swap-pins needs a footprint reference and at least 2 pad numbers: " + spec);
  return g;
}

std::vector<SwapGroup> parse_swap_groups_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open swap-pins file: " + path);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::string trimmed = trim(content);
  std::vector<SwapGroup> out;
  if (trimmed.empty()) return out;

  if (trimmed.front() == '[' || trimmed.front() == '{') {
    const auto j = nlohmann::json::parse(trimmed);
    const auto& arr = j.is_array() ? j : (j.contains("groups") ? j.at("groups") : nlohmann::json::array({j}));
    for (const auto& el : arr) {
      SwapGroup g;
      g.footprint_ref = el.at("ref").get<std::string>();
      for (const auto& p : el.at("pads")) g.pad_numbers.push_back(p.is_string() ? p.get<std::string>() : std::to_string(p.get<int>()));
      g.source = "file";
      if (g.pad_numbers.size() >= 2) out.push_back(std::move(g));
    }
    return out;
  }

  // CSV format: REF,P1,P2,P3
  std::istringstream ls(content);
  std::string line;
  while (std::getline(ls, line)) {
    const std::string t = trim(line);
    if (t.empty() || t[0] == '#') continue;
    std::stringstream ss(t);
    std::string tok;
    SwapGroup g;
    g.source = "file";
    bool first = true;
    while (std::getline(ss, tok, ',')) {
      const std::string v = trim(tok);
      if (v.empty()) continue;
      if (first) {
        g.footprint_ref = v;
        first = false;
      } else {
        g.pad_numbers.push_back(v);
      }
    }
    if (!g.footprint_ref.empty() && g.pad_numbers.size() >= 2) out.push_back(std::move(g));
  }
  return out;
}

std::vector<SwapGroup> detect_swappable_passives(const Board& board) {
  std::vector<SwapGroup> out;
  for (std::size_t fi = 0; fi < board.footprints.size(); ++fi) {
    const auto& fp = board.footprints[fi];
    const std::string pref = ref_prefix(fp.reference);
    if (pref != "R" && pref != "C" && pref != "L" && pref != "FB") continue;
    // Skip polarized capacitors by value/lib_id keywords.
    const std::string ul = upper_ascii(fp.lib_id + " " + fp.value);
    if (pref == "C" && (ul.find("POL") != std::string::npos || ul.find("ELEC") != std::string::npos ||
                        ul.find("TANT") != std::string::npos || ul.find("CP_") != std::string::npos))
      continue;
    std::vector<int> epads;
    for (int pi : fp.pads) {
      const auto& p = board.pads[static_cast<std::size_t>(pi)];
      if (p.type == model::PadType::NpThruHole || p.copper == 0) continue;
      epads.push_back(pi);
    }
    if (epads.size() != 2) continue;
    const auto& p0 = board.pads[static_cast<std::size_t>(epads[0])];
    const auto& p1 = board.pads[static_cast<std::size_t>(epads[1])];
    if (p0.net <= 0 || p1.net <= 0 || p0.net == p1.net) continue;
    if (is_polarized_pin(p0) || is_polarized_pin(p1)) continue;
    SwapGroup g;
    g.footprint_ref = fp.reference;
    g.pad_numbers = {p0.number, p1.number};
    g.source = "auto";
    out.push_back(std::move(g));
  }
  return out;
}

PinSwapResult optimize_pin_swaps(Board& board, const PinSwapOptions& opt) {
  PinSwapResult res;
  std::vector<SwapGroup> groups = opt.groups;
  if (opt.auto_passives) {
    auto auto_g = detect_swappable_passives(board);
    groups.insert(groups.end(), std::make_move_iterator(auto_g.begin()), std::make_move_iterator(auto_g.end()));
  }
  if (groups.empty()) return res;

  // Map footprint reference -> index.
  std::unordered_map<std::string, int> fp_by_ref;
  for (std::size_t fi = 0; fi < board.footprints.size(); ++fi)
    fp_by_ref[board.footprints[fi].reference] = static_cast<int>(fi);

  const std::vector<std::uint8_t> locked = find_locked_pads(board);

  // Resolve each group to board pad indices.
  struct ResolvedGroup {
    int fp = -1;
    std::string ref;
    std::vector<int> pads;
  };
  std::vector<ResolvedGroup> resolved;
  for (const auto& g : groups) {
    const auto it = fp_by_ref.find(g.footprint_ref);
    if (it == fp_by_ref.end()) {
      res.warnings.push_back("swap group footprint '" + g.footprint_ref + "' not found");
      continue;
    }
    const int fi = it->second;
    const auto& fp = board.footprints[static_cast<std::size_t>(fi)];
    ResolvedGroup rg;
    rg.fp = fi;
    rg.ref = fp.reference;
    std::set<int> seen;
    for (const auto& pnum : g.pad_numbers) {
      int found = -1;
      for (int pi : fp.pads) {
        if (board.pads[static_cast<std::size_t>(pi)].number == pnum) {
          found = pi;
          break;
        }
      }
      if (found < 0) {
        res.warnings.push_back("swap group pad '" + g.footprint_ref + "." + pnum + "' not found");
        continue;
      }
      if (locked[static_cast<std::size_t>(found)]) continue;
      if (seen.insert(found).second) rg.pads.push_back(found);
    }
    if (rg.pads.size() >= 2) resolved.push_back(std::move(rg));
  }
  res.groups_considered = static_cast<int>(resolved.size());
  if (resolved.empty()) return res;

  // Snapshot original nets so we can emit minimal final pad_updates.
  std::vector<NetId> orig_nets(board.pads.size(), 0);
  std::vector<std::vector<int>> pads_by_net(board.nets.size());
  for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
    orig_nets[pi] = board.pads[pi].net;
    if (board.pads[pi].net > 0) pads_by_net[static_cast<std::size_t>(board.pads[pi].net)].push_back(static_cast<int>(pi));
  }

  RatsnestMetrics cur = evaluate_ratsnest(board, pads_by_net);
  res.crossings_before = cur.crossings;
  res.wirelength_before_mm = cur.wirelength_nm / 1e6;

  auto replace_pad_in_net = [&](NetId net, int old_pad, int new_pad) {
    if (net <= 0) return;
    auto& v = pads_by_net[static_cast<std::size_t>(net)];
    for (int& p : v) {
      if (p == old_pad) {
        p = new_pad;
        return;
      }
    }
  };

  for (int pass = 0; pass < std::max(1, opt.max_passes); ++pass) {
    bool improved = false;
    for (const auto& rg : resolved) {
      for (std::size_t i = 0; i < rg.pads.size(); ++i) {
        for (std::size_t j = i + 1; j < rg.pads.size(); ++j) {
          const int pa = rg.pads[i], pb = rg.pads[j];
          const NetId na = board.pads[static_cast<std::size_t>(pa)].net;
          const NetId nb = board.pads[static_cast<std::size_t>(pb)].net;
          if (na == nb) continue;

          // Try swapping pa <-> pb.
          board.pads[static_cast<std::size_t>(pa)].net = nb;
          board.pads[static_cast<std::size_t>(pb)].net = na;
          replace_pad_in_net(na, pa, pb);
          replace_pad_in_net(nb, pb, pa);

          const RatsnestMetrics cand = evaluate_ratsnest(board, pads_by_net);
          const bool better = (cand.crossings < cur.crossings) ||
                              (cand.crossings == cur.crossings && cand.wirelength_nm + 1'000.0 < cur.wirelength_nm);
          if (better) {
            cur = cand;
            improved = true;
            PinSwap sw;
            sw.footprint = rg.fp;
            sw.reference = rg.ref;
            sw.pad_a = pa;
            sw.pad_b = pb;
            sw.pad_num_a = board.pads[static_cast<std::size_t>(pa)].number;
            sw.pad_num_b = board.pads[static_cast<std::size_t>(pb)].number;
            sw.old_net_a = na;
            sw.old_net_b = nb;
            sw.net_name_a = board.nets[static_cast<std::size_t>(na)].name;
            sw.net_name_b = board.nets[static_cast<std::size_t>(nb)].name;
            res.swaps.push_back(std::move(sw));
          } else {
            // Revert.
            board.pads[static_cast<std::size_t>(pa)].net = na;
            board.pads[static_cast<std::size_t>(pb)].net = nb;
            replace_pad_in_net(na, pb, pa);
            replace_pad_in_net(nb, pa, pb);
          }
        }
      }
    }
    if (!improved) break;
  }

  res.crossings_after = cur.crossings;
  res.wirelength_after_mm = cur.wirelength_nm / 1e6;
  for (std::size_t pi = 0; pi < board.pads.size(); ++pi) {
    if (board.pads[pi].net != orig_nets[pi]) res.pad_updates.emplace_back(static_cast<int>(pi), board.pads[pi].net);
  }
  return res;
}

nlohmann::json pin_swaps_json(const Board& board, const PinSwapResult& res) {
  nlohmann::json j;
  j["groups_considered"] = res.groups_considered;
  j["swaps_applied"] = res.swaps.size();
  j["pads_changed"] = res.pad_updates.size();
  j["crossings_before"] = res.crossings_before;
  j["crossings_after"] = res.crossings_after;
  j["wirelength_before_mm"] = std::round(res.wirelength_before_mm * 1000.0) / 1000.0;
  j["wirelength_after_mm"] = std::round(res.wirelength_after_mm * 1000.0) / 1000.0;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& sw : res.swaps) {
    arr.push_back({{"footprint", sw.reference},
                   {"pad_a", sw.pad_num_a},
                   {"pad_b", sw.pad_num_b},
                   {"net_a_before", sw.net_name_a},
                   {"net_b_before", sw.net_name_b},
                   {"net_a_after", sw.net_name_b},
                   {"net_b_after", sw.net_name_a}});
  }
  j["swaps"] = std::move(arr);
  nlohmann::json upd = nlohmann::json::array();
  for (const auto& [pi, net] : res.pad_updates) {
    const auto& p = board.pads[static_cast<std::size_t>(pi)];
    const std::string ref = p.footprint >= 0 ? board.footprints[static_cast<std::size_t>(p.footprint)].reference : "?";
    upd.push_back({{"footprint", ref}, {"pad", p.number}, {"net", board.nets[static_cast<std::size_t>(net)].name}});
  }
  j["pad_assignments"] = std::move(upd);
  if (!res.warnings.empty()) j["warnings"] = res.warnings;
  return j;
}

}  // namespace tmk::passes
