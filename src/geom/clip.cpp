// SPDX-License-Identifier: GPL-3.0-or-later
#include "geom/clip.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

#include <clipper2/clipper.h>

namespace tmk::geom {

namespace {

namespace c2 = Clipper2Lib;

c2::Paths64 to_c2(const Rings& rs) {
  c2::Paths64 out;
  out.reserve(rs.size());
  for (const auto& r : rs) {
    c2::Path64 p;
    p.reserve(r.size());
    for (const auto& q : r) p.emplace_back(q.x, q.y);
    out.push_back(std::move(p));
  }
  return out;
}

Ring from_c2(const c2::Path64& p) {
  Ring r;
  r.reserve(p.size());
  for (const auto& q : p) r.push_back({q.x, q.y});
  return r;
}

Rings from_c2(const c2::Paths64& ps) {
  Rings out;
  out.reserve(ps.size());
  for (const auto& p : ps)
    if (p.size() >= 3) out.push_back(from_c2(p));
  return out;
}

Rings boolean(c2::ClipType op, c2::FillRule rule, const Rings& a, const Rings& b) {
  return from_c2(c2::BooleanOp(op, rule, to_c2(a), to_c2(b)));
}

// Clipper2 rounds joins with chords on the true arc and offsets straight edges exactly. Growing by a tolerance
// puts every chord outside the arc; a tolerance of at most 1 µm keeps straight edges within 1 µm of exact
// (KiCad's ERROR_OUTSIDE moves only the arcs).
c2::Paths64 grow_round(const c2::Paths64& ps, c2::EndType end, Coord delta, Coord max_error) {
  const Coord tol = std::min<Coord>(max_error, 1'000);
  return c2::InflatePaths(ps, static_cast<double>(delta + tol), c2::JoinType::Round, end, 2.0, static_cast<double>(tol));
}

}  // namespace

Rings unite(const Rings& a) { return boolean(c2::ClipType::Union, c2::FillRule::NonZero, a, {}); }
Rings subtract(const Rings& a, const Rings& b) { return boolean(c2::ClipType::Difference, c2::FillRule::NonZero, a, b); }
Rings intersect(const Rings& a, const Rings& b) { return boolean(c2::ClipType::Intersection, c2::FillRule::NonZero, a, b); }
Rings rect_clip(const Rings& a, const Box& b) {
  if (a.empty() || b.empty()) return {};
  return from_c2(c2::RectClip(c2::Rect64(b.x0, b.y0, b.x1, b.y1), to_c2(a)));
}
Rings even_odd(const Rings& loops) { return boolean(c2::ClipType::Union, c2::FillRule::EvenOdd, loops, {}); }

Rings offset(const Rings& a, Coord delta, Corners corners, Coord max_error) {
  if (delta == 0) return a;
  const auto jt = corners == Corners::Round ? c2::JoinType::Round : c2::JoinType::Square;
  return from_c2(c2::InflatePaths(to_c2(a), static_cast<double>(delta), jt, c2::EndType::Polygon, 2.0, static_cast<double>(max_error)));
}

Ring circle_ring(Point centre, Coord radius, Coord max_error) {
  // n segments whose chords stay within max_error of the circle; vertices on radius / cos(pi / n) keep every
  // chord outside it.
  const double r = static_cast<double>(radius);
  const double err = std::max<double>(1.0, static_cast<double>(max_error));
  int n = 8;
  if (r > err) n = std::max(8, static_cast<int>(std::ceil(std::numbers::pi / std::acos(1.0 - err / r))));
  n = (n + 3) / 4 * 4;  // symmetric about both axes
  const double rv = r / std::cos(std::numbers::pi / n);
  Ring out;
  out.reserve(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    const double a = 2 * std::numbers::pi * i / n;
    out.push_back({centre.x + std::llround(rv * std::cos(a)), centre.y + std::llround(rv * std::sin(a))});
  }
  return out;
}

Rings shape_rings(const Shape& s, Coord grow, Coord max_error) {
  const Coord r = s.r + grow;
  if (s.pts.empty() || r < 0) return {};
  if (s.pts.size() == 1) return r > 0 ? Rings{circle_ring(s.pts.front(), r, max_error)} : Rings{};
  if (s.closed) {
    if (r == 0) return unite({s.pts});
    return from_c2(grow_round(to_c2({s.pts}), c2::EndType::Polygon, r, max_error));
  }
  if (r == 0) return {};
  return from_c2(grow_round(to_c2({s.pts}), c2::EndType::Round, r, max_error));
}

double area(const Ring& r) {
  const std::size_t n = r.size();
  if (n < 3) return 0.0;
  double a = 0.0;
  for (std::size_t i = 0, j = n - 1; i < n; j = i++)
    a += static_cast<double>(r[j].y + r[i].y) * static_cast<double>(r[j].x - r[i].x);
  return a * 0.5;
}

double area(const Rings& rs) {
  double a = 0;
  for (const auto& r : rs) a += area(r);
  return a;
}

bool contains(const Rings& rs, Point p) {
  // Direct AABB + exact crossing test without allocating/copying Clipper2 Path64 buffers.
  int winding = 0;
  for (const auto& r : rs) {
    const std::size_t n = r.size();
    if (n < 3) continue;
    Coord x0 = r[0].x, x1 = r[0].x, y0 = r[0].y, y1 = r[0].y;
    for (std::size_t i = 1; i < n; ++i) {
      if (r[i].x < x0) x0 = r[i].x;
      if (r[i].x > x1) x1 = r[i].x;
      if (r[i].y < y0) y0 = r[i].y;
      if (r[i].y > y1) y1 = r[i].y;
    }
    if (p.x < x0 || p.x > x1 || p.y < y0 || p.y > y1) continue;
    bool in = false;
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
      const Point a = r[j], b = r[i];
      if ((a.y > p.y && b.y > p.y) || (a.y < p.y && b.y < p.y)) continue;
      const Coord xmin = std::min(a.x, b.x), xmax = std::max(a.x, b.x);
      if (a.y == b.y) {
        if (p.x >= xmin && p.x <= xmax) return true;
        continue;
      }
      if (p.x > xmax) continue;
      const bool straddle = (a.y > p.y) != (b.y > p.y);
      if (p.x < xmin) {
        if (straddle) in = !in;
        continue;
      }
      const i128 o = orient(a, b, p);
      if (o == 0) return true;
      if (straddle && ((b.y > a.y) ? (o > 0) : (o < 0))) in = !in;
    }
    if (in) winding += area(r) > 0 ? 1 : -1;
  }
  return winding > 0;
}

std::vector<Polygon> from_c2_tree(const c2::PolyTree64& tree) {
  std::vector<Polygon> out;
  // Outer rings at even depths, their holes as children; islands inside holes are outers again.
  std::vector<const c2::PolyPath64*> stack{&tree};
  while (!stack.empty()) {
    const auto* node = stack.back();
    stack.pop_back();
    for (std::size_t i = 0; i < node->Count(); ++i) {
      const auto* outer = node->Child(i);
      Polygon poly;
      poly.outer = from_c2(outer->Polygon());
      for (std::size_t k = 0; k < outer->Count(); ++k) {
        const auto* hole = outer->Child(k);
        poly.holes.push_back(from_c2(hole->Polygon()));
        stack.push_back(hole);
      }
      out.push_back(std::move(poly));
    }
  }
  return out;
}

std::vector<Polygon> polygons(const Rings& rs) {
  c2::PolyTree64 tree;
  c2::BooleanOp(c2::ClipType::Union, c2::FillRule::NonZero, to_c2(rs), {}, tree);
  return from_c2_tree(tree);
}

std::vector<Polygon> offset_polygons(const Rings& a, Coord delta, Corners corners, Coord max_error) {
  if (delta == 0) return polygons(a);
  const auto jt = corners == Corners::Round ? c2::JoinType::Round : c2::JoinType::Square;
  c2::ClipperOffset co(2.0, static_cast<double>(max_error));
  co.AddPaths(to_c2(a), jt, c2::EndType::Polygon);
  c2::PolyTree64 tree;
  co.Execute(static_cast<double>(delta), tree);
  return from_c2_tree(tree);
}

std::vector<Polygon> subtract_polygons(const Rings& a, const Rings& b) {
  c2::PolyTree64 tree;
  c2::BooleanOp(c2::ClipType::Difference, c2::FillRule::NonZero, to_c2(a), to_c2(b), tree);
  return from_c2_tree(tree);
}

Ring fracture(const Polygon& p) {
  if (p.holes.empty() || p.outer.empty()) {
    Ring ring = p.outer;
    ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
    while (ring.size() > 1 && ring.front() == ring.back()) ring.pop_back();
    return ring;
  }
  std::vector<std::pair<std::size_t, std::size_t>> order;  // (hole, index of its leftmost vertex)
  std::size_t extra_pts = 0;
  for (std::size_t h = 0; h < p.holes.size(); ++h) {
    const auto& hole = p.holes[h];
    if (hole.size() < 3) continue;
    std::size_t lm = 0;
    for (std::size_t i = 1; i < hole.size(); ++i)
      if (hole[i].x < hole[lm].x || (hole[i].x == hole[lm].x && hole[i].y < hole[lm].y)) lm = i;
    order.emplace_back(h, lm);
    extra_pts += hole.size() + 3;
  }
  std::stable_sort(order.begin(), order.end(), [&](const auto& a, const auto& b) {
    const Point pa = p.holes[a.first][a.second], pb = p.holes[b.first][b.second];
    return pa.x != pb.x ? pa.x < pb.x : pa.y < pb.y;
  });
  // Index-linked ring avoids O(|ring|) vector reallocations and copies per hole while preserving exact vertex order.
  std::vector<Point> pts;
  std::vector<std::size_t> next_v;
  pts.reserve(p.outer.size() + extra_pts);
  next_v.reserve(p.outer.size() + extra_pts);
  for (std::size_t i = 0; i < p.outer.size(); ++i) {
    pts.push_back(p.outer[i]);
    next_v.push_back(i + 1 < p.outer.size() ? i + 1 : 0);
  }
  std::size_t len = p.outer.size();
  for (const auto& [h, lm] : order) {
    const auto& hole = p.holes[h];
    const Point s = hole[lm];
    const Coord sy = s.y;
    const double sxd = static_cast<double>(s.x);
    // Nearest crossing of the ray from s towards -x with the current ring (strict '>' preserves earliest-edge tie-break).
    std::size_t best_u = SIZE_MAX;
    double best_x = 0;
    std::size_t cur = 0;
    for (std::size_t step = 0; step < len; ++step) {
      const std::size_t nxt = next_v[cur];
      const Point a = pts[cur], b = pts[nxt];
      if (!((a.y > sy && b.y > sy) || (a.y < sy && b.y < sy))) {
        double x;
        bool ok = true;
        if (a.y == b.y) {
          x = static_cast<double>(std::min(std::max(a.x, b.x), s.x));
          if (x < static_cast<double>(std::min(a.x, b.x))) ok = false;
        } else {
          x = static_cast<double>(a.x) + static_cast<double>(sy - a.y) * static_cast<double>(b.x - a.x) / static_cast<double>(b.y - a.y);
        }
        if (ok && x <= sxd && (best_u == SIZE_MAX || x > best_x)) {
          best_u = cur;
          best_x = x;
        }
      }
      cur = nxt;
    }
    if (best_u == SIZE_MAX) continue;  // not inside the outline (cannot happen for a valid polygon)
    const Point q{std::llround(best_x), sy};
    const std::size_t after = next_v[best_u];
    const std::size_t base = pts.size();
    pts.push_back(q);
    for (std::size_t k = 0; k <= hole.size(); ++k) pts.push_back(hole[(lm + k) % hole.size()]);
    pts.push_back(q);
    const std::size_t added = hole.size() + 3;
    next_v.resize(base + added);
    next_v[best_u] = base;
    for (std::size_t k = 0; k + 1 < added; ++k) next_v[base + k] = base + k + 1;
    next_v[base + added - 1] = after;
    len += added;
  }
  Ring ring;
  ring.reserve(len);
  std::size_t cur = 0;
  for (std::size_t step = 0; step < len; ++step) {
    ring.push_back(pts[cur]);
    cur = next_v[cur];
  }
  ring.erase(std::unique(ring.begin(), ring.end()), ring.end());
  while (ring.size() > 1 && ring.front() == ring.back()) ring.pop_back();
  return ring;
}

}  // namespace tmk::geom
