// SPDX-License-Identifier: GPL-3.0-or-later
#include "analysis/crosstalk.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "drc/rule_engine.hpp"
#include "route/diff_pair.hpp"

namespace tmk::analysis {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Accum {
  Coord parallel_len = 0;
  Coord min_gap = std::numeric_limits<Coord>::max();
  Coord thresh_at_min = 0;
  geom::Point worst_a{};
  geom::Point worst_b{};
};

}  // namespace

CrosstalkReport audit_crosstalk(const model::Board& board, const model::DesignRules& rules,
                                const std::vector<model::Track>& extra_tracks, const CrosstalkOptions& opt) {
  CrosstalkReport rep;
  std::set<std::pair<model::NetId, model::NetId>> dp_partners;
  if (opt.skip_diff_pairs) {
    const drc::RuleEngine re(board, rules);
    for (const auto& [a, b] : route::named_pairs(board, re)) {
      dp_partners.insert({std::min(a, b), std::max(a, b)});
    }
  }

  std::map<int, std::vector<model::Track>> by_layer;
  for (const auto& t : board.tracks)
    if (t.net > 0 && t.a != t.b) by_layer[t.layer].push_back(t);
  for (const auto& t : extra_tracks)
    if (t.net > 0 && t.a != t.b) by_layer[t.layer].push_back(t);

  const double cos_thresh = std::cos(opt.max_angle_deg * kPi / 180.0);
  using Key = std::tuple<model::NetId, model::NetId, int>;
  std::map<Key, Accum> accums;

  for (const auto& [layer, trs] : by_layer) {
    for (std::size_t i = 0; i < trs.size(); ++i) {
      const auto& t1 = trs[i];
      const double dx1 = static_cast<double>(t1.b.x - t1.a.x);
      const double dy1 = static_cast<double>(t1.b.y - t1.a.y);
      const double l1 = std::hypot(dx1, dy1);
      if (l1 <= 0.0) continue;
      const double ux1 = dx1 / l1, uy1 = dy1 / l1;

      for (std::size_t j = i + 1; j < trs.size(); ++j) {
        const auto& t2 = trs[j];
        if (t1.net == t2.net) continue;
        const model::NetId na = std::min(t1.net, t2.net);
        const model::NetId nb = std::max(t1.net, t2.net);
        if (dp_partners.count({na, nb}) > 0) continue;

        const double dx2 = static_cast<double>(t2.b.x - t2.a.x);
        const double dy2 = static_cast<double>(t2.b.y - t2.a.y);
        const double l2 = std::hypot(dx2, dy2);
        if (l2 <= 0.0) continue;
        const double ux2 = dx2 / l2, uy2 = dy2 / l2;
        if (std::fabs(ux1 * ux2 + uy1 * uy2) < cos_thresh) continue;

        ++rep.pairs_checked;
        // Project t2 endpoints onto t1's coordinate axis [0, l1].
        const double p2a = (static_cast<double>(t2.a.x - t1.a.x) * ux1) + (static_cast<double>(t2.a.y - t1.a.y) * uy1);
        const double p2b = (static_cast<double>(t2.b.x - t1.a.x) * ux1) + (static_cast<double>(t2.b.y - t1.a.y) * uy1);
        const double lo = std::max(0.0, std::min(p2a, p2b));
        const double hi = std::min(l1, std::max(p2a, p2b));
        if (hi <= lo) continue;

        const double mid_s = 0.5 * (lo + hi);
        const double mx1 = static_cast<double>(t1.a.x) + ux1 * mid_s;
        const double my1 = static_cast<double>(t1.a.y) + uy1 * mid_s;
        const double span2 = p2b - p2a;
        const double f2 = std::fabs(span2) > 1e-6 ? std::clamp((mid_s - p2a) / span2, 0.0, 1.0) : 0.5;
        const double mx2 = static_cast<double>(t2.a.x) + dx2 * f2;
        const double my2 = static_cast<double>(t2.a.y) + dy2 * f2;
        const double center_dist = std::hypot(mx2 - mx1, my2 - my1);
        const Coord edge_gap = static_cast<Coord>(std::llround(center_dist)) - (t1.width + t2.width) / 2;
        const Coord thresh = std::max(opt.min_gap, static_cast<Coord>(std::llround(opt.spacing_widths * static_cast<double>(std::max(t1.width, t2.width)))));
        if (edge_gap >= thresh) continue;

        auto& a = accums[{na, nb, layer}];
        a.parallel_len += static_cast<Coord>(std::llround(hi - lo));
        if (edge_gap < a.min_gap) {
          a.min_gap = edge_gap;
          a.thresh_at_min = thresh;
          const geom::Point p1{static_cast<Coord>(std::llround(mx1)), static_cast<Coord>(std::llround(my1))};
          const geom::Point p2{static_cast<Coord>(std::llround(mx2)), static_cast<Coord>(std::llround(my2))};
          a.worst_a = t1.net == na ? p1 : p2;
          a.worst_b = t1.net == na ? p2 : p1;
        }
      }
    }
  }

  for (const auto& [k, a] : accums) {
    if (a.parallel_len <= opt.max_parallel_length) continue;
    const auto [na, nb, layer] = k;
    rep.findings.push_back({na, nb, layer, a.parallel_len, a.min_gap, a.thresh_at_min, a.worst_a, a.worst_b});
  }
  std::sort(rep.findings.begin(), rep.findings.end(), [](const CrosstalkFinding& x, const CrosstalkFinding& y) {
    return std::tie(y.parallel_length, x.net_a, x.net_b, x.layer) < std::tie(x.parallel_length, y.net_a, y.net_b, y.layer);
  });
  return rep;
}

nlohmann::json crosstalk_json(const model::Board& board, const CrosstalkReport& report) {
  nlohmann::json arr = nlohmann::json::array();
  auto net_name = [&](model::NetId id) {
    return id >= 0 && static_cast<std::size_t>(id) < board.nets.size() ? board.nets[static_cast<std::size_t>(id)].name : std::string("?");
  };
  for (const auto& f : report.findings) {
    arr.push_back({
        {"net_a", net_name(f.net_a)},
        {"net_b", net_name(f.net_b)},
        {"layer", board.copper_name(f.layer)},
        {"parallel_mm", std::round(nm_to_mm(f.parallel_length) * 1000.0) / 1000.0},
        {"min_gap_mm", std::round(nm_to_mm(f.min_edge_gap) * 1000.0) / 1000.0},
        {"threshold_mm", std::round(nm_to_mm(f.threshold_gap) * 1000.0) / 1000.0},
        {"worst_a_mm", {nm_to_mm(f.worst_a.x), nm_to_mm(f.worst_a.y)}},
        {"worst_b_mm", {nm_to_mm(f.worst_b.x), nm_to_mm(f.worst_b.y)}},
    });
  }
  return {{"pairs_checked", report.pairs_checked}, {"findings_count", report.findings.size()}, {"findings", std::move(arr)}};
}

}  // namespace tmk::analysis
