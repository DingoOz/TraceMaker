// SPDX-License-Identifier: GPL-3.0-or-later
#include "place/wirelength.hpp"

#include <algorithm>
#include <climits>
#include <cstdlib>

namespace tmk::place {

Coord net_hpwl(const Problem& p, const Placement& pl, int net) {
  const PNet& hn = p.nets[z(net)];
  if (hn.affinity && hn.pins.size() == 2 && (!hn.alt_pins.empty() || hn.hinge_pct > 0)) {
    // A held tie (D202): the distance to the nearest candidate pin, then the hinge.
    const Point a = pl.pin(p, hn.pins[0]);
    auto manhattan = [&](int pi) -> Coord {
      const Point q = pl.pin(p, pi);
      return (q.x > a.x ? q.x - a.x : a.x - q.x) + (q.y > a.y ? q.y - a.y : a.y - q.y);
    };
    Coord d = manhattan(hn.pins[1]);
    for (int pi : hn.alt_pins) d = std::min(d, manhattan(pi));
    if (hn.hinge_pct > 0 && d > hn.hinge_target) d += (d - hn.hinge_target) / 100 * hn.hinge_pct;
    return d;
  }
  Coord x0 = LLONG_MAX, x1 = LLONG_MIN, y0 = LLONG_MAX, y1 = LLONG_MIN;
  for (int pi : p.nets[z(net)].pins) {
    const Point q = pl.pin(p, pi);
    x0 = std::min(x0, q.x);
    x1 = std::max(x1, q.x);
    y0 = std::min(y0, q.y);
    y1 = std::max(y1, q.y);
  }
  const PNet& n = p.nets[z(net)];
  if (n.has_ax) x0 = std::min(x0, n.ax), x1 = std::max(x1, n.ax);
  if (n.has_ay) y0 = std::min(y0, n.ay), y1 = std::max(y1, n.ay);
  return (x1 - x0) + (y1 - y0);
}

std::int64_t weighted_hpwl(const Problem& p, const Placement& pl) {
  std::int64_t s = 0;
  for (std::size_t n = 0; n < p.nets.size(); ++n) s += p.nets[n].weight * net_hpwl(p, pl, static_cast<int>(n));
  return s;
}

std::array<int, 2> side_counts(const Problem& p, const Placement& pl, int net) {
  std::array<int, 2> c{0, 0};
  if (p.nets[z(net)].affinity) return c;
  for (int pi : p.nets[z(net)].pins) {
    const Pin& q = p.pins[z(pi)];
    if (q.one_side) ++c[z(p.parts[z(q.part)].side_in(pl.rot[z(q.part)]))];
  }
  return c;
}

std::int64_t side_vias(const Problem& p, const Placement& pl, bool weighted) {
  std::int64_t s = 0;
  for (std::size_t n = 0; n < p.nets.size(); ++n) {
    const auto c = side_counts(p, pl, static_cast<int>(n));
    s += (weighted ? p.nets[n].weight : 1) * std::min(c[0], c[1]);
  }
  return s;
}

std::int64_t total_hpwl(const Problem& p, const Placement& pl) {
  std::int64_t s = 0;
  for (std::size_t n = 0; n < p.nets.size(); ++n)
    if (!p.nets[n].affinity) s += net_hpwl(p, pl, static_cast<int>(n));
  return s;
}

void net_mst(const std::vector<Point>& pts, int net, std::vector<Seg>& out) {
  const std::size_t n = pts.size();
  if (n < 2) return;
  if (n == 2) {
    out.push_back(Seg{pts[0], pts[1], net});
    return;
  }
  auto run_prim = [&](Coord* d, int* from, std::uint8_t* in) {
    for (std::size_t i = 0; i < n; ++i) {
      d[i] = LLONG_MAX;
      from[i] = -1;
      in[i] = 0;
    }
    d[0] = 0;
    for (std::size_t it = 0; it < n; ++it) {
      std::size_t best = n;
      Coord best_d = LLONG_MAX;
      for (std::size_t i = 0; i < n; ++i) {
        if (!in[i] && (best == n || d[i] < best_d)) {
          best = i;
          best_d = d[i];
        }
      }
      in[best] = 1;
      if (from[best] >= 0) out.push_back(Seg{pts[z(from[best])], pts[best], net});
      const Point pb = pts[best];
      for (std::size_t i = 0; i < n; ++i) {
        if (in[i]) continue;
        const Coord w = std::llabs(pts[i].x - pb.x) + std::llabs(pts[i].y - pb.y);
        if (w < d[i]) {
          d[i] = w;
          from[i] = static_cast<int>(best);
        }
      }
    }
  };
  if (n <= 64) {
    Coord d[64];
    int from[64];
    std::uint8_t in[64];
    run_prim(d, from, in);
    return;
  }
  std::vector<Coord> d(n);
  std::vector<int> from(n);
  std::vector<std::uint8_t> in(n);
  run_prim(d.data(), from.data(), in.data());
}

bool proper_cross(const Seg& s, const Seg& t) {
  const Coord sx0 = std::min(s.a.x, s.b.x), sx1 = std::max(s.a.x, s.b.x);
  const Coord tx0 = std::min(t.a.x, t.b.x), tx1 = std::max(t.a.x, t.b.x);
  if (sx1 < tx0 || tx1 < sx0) return false;
  const Coord sy0 = std::min(s.a.y, s.b.y), sy1 = std::max(s.a.y, s.b.y);
  const Coord ty0 = std::min(t.a.y, t.b.y), ty1 = std::max(t.a.y, t.b.y);
  if (sy1 < ty0 || ty1 < sy0) return false;
  const std::uint64_t bound = static_cast<std::uint64_t>(sx1 - sx0) | static_cast<std::uint64_t>(sy1 - sy0) |
                              static_cast<std::uint64_t>(tx1 - tx0) | static_cast<std::uint64_t>(ty1 - ty0);
  if (bound < (std::uint64_t{1} << 30)) {
    const Coord sdx = s.b.x - s.a.x, sdy = s.b.y - s.a.y;
    const std::int64_t o1 = sdx * (t.a.y - s.a.y) - sdy * (t.a.x - s.a.x);
    const std::int64_t o2 = sdx * (t.b.y - s.a.y) - sdy * (t.b.x - s.a.x);
    if (o1 == 0 || o2 == 0 || (o1 ^ o2) >= 0) return false;
    const Coord tdx = t.b.x - t.a.x, tdy = t.b.y - t.a.y;
    const std::int64_t o3 = tdx * (s.a.y - t.a.y) - tdy * (s.a.x - t.a.x);
    const std::int64_t o4 = tdx * (s.b.y - t.a.y) - tdy * (s.b.x - t.a.x);
    return o3 != 0 && o4 != 0 && (o3 ^ o4) < 0;
  }
  const geom::i128 o1 = geom::orient(s.a, s.b, t.a), o2 = geom::orient(s.a, s.b, t.b);
  if (!((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0))) return false;
  const geom::i128 o3 = geom::orient(t.a, t.b, s.a), o4 = geom::orient(t.a, t.b, s.b);
  return (o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0);
}

std::vector<Seg> airwires(const Problem& p, const Placement& pl) {
  std::vector<Seg> out;
  std::vector<Point> pts;
  for (std::size_t n = 0; n < p.nets.size(); ++n) {
    if (!p.nets[n].signal) continue;
    pts.clear();
    for (int pi : p.nets[n].pins) pts.push_back(pl.pin(p, pi));
    net_mst(pts, static_cast<int>(n), out);
  }
  return out;
}

std::int64_t count_crossings(const Problem& p, const Placement& pl) {
  const auto w = airwires(p, pl);
  std::int64_t c = 0;
  for (std::size_t i = 0; i < w.size(); ++i)
    for (std::size_t j = i + 1; j < w.size(); ++j)
      if (w[i].net != w[j].net && proper_cross(w[i], w[j])) ++c;
  return c;
}

}  // namespace tmk::place
