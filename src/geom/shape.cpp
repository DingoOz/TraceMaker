// SPDX-License-Identifier: GPL-3.0-or-later
#include "geom/shape.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace tmk::geom {

Shape Shape::point(Point p, Coord r) {
  Shape s;
  s.pts = {p};
  s.r = r;
  s.update_box();
  return s;
}
Shape Shape::segment(Point a, Point b, Coord r) {
  Shape s;
  s.pts = {a, b};
  s.r = r;
  s.update_box();
  return s;
}
Shape Shape::polyline(std::vector<Point> pts, Coord r) {
  Shape s;
  s.pts = std::move(pts);
  s.r = r;
  s.update_box();
  return s;
}
Shape Shape::polygon(std::vector<Point> pts, Coord r) {
  Shape s;
  s.pts = std::move(pts);
  if (s.pts.size() > 1 && s.pts.front() == s.pts.back()) s.pts.pop_back();
  s.r = r;
  s.closed = s.pts.size() >= 3;
  s.update_box();
  return s;
}
void Shape::update_box() {
  box = Box{};
  for (const auto& p : pts) box.add(p);
  axis_rect = closed && pts.size() == 4 &&
              ((pts[0].x == pts[1].x && pts[1].y == pts[2].y && pts[2].x == pts[3].x && pts[3].y == pts[0].y &&
                pts[0].y != pts[1].y && pts[1].x != pts[2].x) ||
               (pts[0].y == pts[1].y && pts[1].x == pts[2].x && pts[2].y == pts[3].y && pts[3].x == pts[0].x &&
                pts[0].x != pts[1].x && pts[1].y != pts[2].y));
  box = box.inflated(r);
}
void Shape::set_point(Point p, Coord radius) {
  pts.resize(1);
  pts[0] = p;
  r = radius;
  closed = false;
  axis_rect = false;
  box = Box{p.x - radius, p.y - radius, p.x + radius, p.y + radius};
}

namespace {
inline bool box_box_closer(Coord ax0, Coord ay0, Coord ax1, Coord ay1, Coord bx0, Coord by0, Coord bx1, Coord by1, Coord t) {
  const Coord dx = ax1 < bx0 ? (bx0 - ax1) : (ax0 > bx1 ? (ax0 - bx1) : 0);
  const Coord dy = ay1 < by0 ? (by0 - ay1) : (ay0 > by1 ? (ay0 - by1) : 0);
  if (dx == 0 && dy == 0) return true;
  if (dx >= t || dy >= t) return false;
  if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
  return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
}
inline bool point_rect_closer(Point p, Coord rx0, Coord ry0, Coord rx1, Coord ry1, Coord t) {
  const Coord dx = p.x < rx0 ? (rx0 - p.x) : (p.x > rx1 ? (p.x - rx1) : 0);
  const Coord dy = p.y < ry0 ? (ry0 - p.y) : (p.y > ry1 ? (p.y - ry1) : 0);
  if (dx == 0 && dy == 0) return true;
  if (dx >= t || dy >= t) return false;
  if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
  return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
}
}  // namespace

namespace {
inline i128 dot(Point a, Point b, Point c, Point d) {  // (b-a)·(d-c)
  return static_cast<i128>(b.x - a.x) * (d.x - c.x) + static_cast<i128>(b.y - a.y) * (d.y - c.y);
}
inline i128 sq(Point a, Point b) {
  const i128 dx = b.x - a.x, dy = b.y - a.y;
  return dx * dx + dy * dy;
}
inline int sgn(i128 v) { return (v > 0) - (v < 0); }
inline bool on_segment(Point a, Point b, Point p) {  // p collinear with ab: within the box?
  return std::min(a.x, b.x) <= p.x && p.x <= std::max(a.x, b.x) && std::min(a.y, b.y) <= p.y && p.y <= std::max(a.y, b.y);
}
}  // namespace

bool segments_intersect(Point a, Point b, Point c, Point d) {
  const int o1 = sgn(orient(a, b, c)), o2 = sgn(orient(a, b, d)), o3 = sgn(orient(c, d, a)), o4 = sgn(orient(c, d, b));
  if (o1 != o2 && o3 != o4) return true;
  if (o1 == 0 && on_segment(a, b, c)) return true;
  if (o2 == 0 && on_segment(a, b, d)) return true;
  if (o3 == 0 && on_segment(c, d, a)) return true;
  if (o4 == 0 && on_segment(c, d, b)) return true;
  return false;
}

bool point_seg_closer(Point p, Point a, Point b, Coord t) {
  if (t <= 0) return false;
  const Coord xlo = std::min(a.x, b.x), xhi = std::max(a.x, b.x);
  if (p.x + t <= xlo || p.x - t >= xhi) return false;
  const Coord ylo = std::min(a.y, b.y), yhi = std::max(a.y, b.y);
  if (p.y + t <= ylo || p.y - t >= yhi) return false;
  // Axis-aligned segments (most pad edges and H/V tracks): AABB check already guarantees |perp| < t.
  if (a.x == b.x) {
    if (p.y >= ylo && p.y <= yhi) return true;
    const Coord dx = p.x - a.x, dy = p.y - (p.y < ylo ? ylo : yhi);
    if ((std::llabs(dx) | std::llabs(dy) | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
    return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
  }
  if (a.y == b.y) {
    if (p.x >= xlo && p.x <= xhi) return true;
    const Coord dx = p.x - (p.x < xlo ? xlo : xhi), dy = p.y - a.y;
    if ((std::llabs(dx) | std::llabs(dy) | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
    return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
  }
  const Coord dx = b.x - a.x, dy = b.y - a.y;
  const Coord px = p.x - a.x, py = p.y - a.y;
  // Fast 64-bit exact path when deltas < 2^30 (~1.07 m): avoids 128x128 multiplies.
  if ((std::llabs(dx) | std::llabs(dy) | std::llabs(px) | std::llabs(py) | t) < (Coord{1} << 30)) {
    const std::int64_t t2 = t * t;
    const std::int64_t len2 = dx * dx + dy * dy;
    const std::int64_t proj = dx * px + dy * py;
    if (proj <= 0) return px * px + py * py < t2;
    if (proj >= len2) {
      const Coord qx = p.x - b.x, qy = p.y - b.y;
      return qx * qx + qy * qy < t2;
    }
    const std::int64_t cr = dx * py - dy * px;
    return static_cast<i128>(cr) * cr < static_cast<i128>(t2) * len2;
  }
  const i128 t2 = static_cast<i128>(t) * t;
  const i128 len2 = sq(a, b);
  if (len2 == 0) return sq(a, p) < t2;
  const i128 proj = dot(a, b, a, p);
  if (proj <= 0) return sq(a, p) < t2;
  if (proj >= len2) return sq(b, p) < t2;
  const i128 cr = orient(a, b, p);
  return cr * cr < t2 * len2;
}

bool seg_seg_closer(Point a, Point b, Point c, Point d, Coord t) {
  if (t <= 0) return false;
  const Coord ax0 = std::min(a.x, b.x), ax1 = std::max(a.x, b.x);
  const Coord cx0 = std::min(c.x, d.x), cx1 = std::max(c.x, d.x);
  if (ax1 + t <= cx0 || cx1 + t <= ax0) return false;
  const Coord ay0 = std::min(a.y, b.y), ay1 = std::max(a.y, b.y);
  const Coord cy0 = std::min(c.y, d.y), cy1 = std::max(c.y, d.y);
  if (ay1 + t <= cy0 || cy1 + t <= ay0) return false;
  // Two axis-aligned segments are degenerate axis-aligned boxes: exact distance in O(1) without orient/project.
  if ((ax0 == ax1 || ay0 == ay1) && (cx0 == cx1 || cy0 == cy1))
    return box_box_closer(ax0, ay0, ax1, ay1, cx0, cy0, cx1, cy1, t);
  // A degenerate segment reduces to point-to-segment distance; its endpoint distances cannot be smaller.
  if (c == d) return point_seg_closer(c, a, b, t);
  if (a == b) return point_seg_closer(a, c, d, t);
  // Skip segments_intersect (4x orient) when the segments' zero-margin bounding boxes do not overlap.
  if (ax1 >= cx0 && cx1 >= ax0 && ay1 >= cy0 && cy1 >= ay0 && segments_intersect(a, b, c, d)) return true;
  return point_seg_closer(a, c, d, t) || point_seg_closer(b, c, d, t) || point_seg_closer(c, a, b, t) ||
         point_seg_closer(d, a, b, t);
}

long double point_seg_dist(Point p, Point a, Point b) {
  const long double len2 = static_cast<long double>(sq(a, b));
  if (len2 == 0) return std::sqrt(static_cast<long double>(sq(a, p)));
  const long double proj = static_cast<long double>(dot(a, b, a, p));
  if (proj <= 0) return std::sqrt(static_cast<long double>(sq(a, p)));
  if (proj >= len2) return std::sqrt(static_cast<long double>(sq(b, p)));
  return std::fabs(static_cast<long double>(orient(a, b, p))) / std::sqrt(len2);
}

long double seg_seg_dist(Point a, Point b, Point c, Point d) {
  if (segments_intersect(a, b, c, d)) return 0;
  return std::min({point_seg_dist(a, c, d), point_seg_dist(b, c, d), point_seg_dist(c, a, b), point_seg_dist(d, a, b)});
}

namespace {
// One edge of the crossing-number test: -1 when p lies on the edge, 1 when the edge crosses p's ray to +x, else 0.
inline int pip_edge(Point p, Point a, Point b) {
  if ((a.y > p.y && b.y > p.y) || (a.y < p.y && b.y < p.y)) return 0;
  const Coord xmin = std::min(a.x, b.x), xmax = std::max(a.x, b.x);
  if (a.y == b.y) return (p.x >= xmin && p.x <= xmax) ? -1 : 0;
  if (p.x > xmax) return 0;
  const bool straddle = (a.y > p.y) != (b.y > p.y);
  if (p.x < xmin) return straddle ? 1 : 0;
  // p lies inside the edge's bounding box: one exact orient decides both boundary and crossing.
  const Coord dx = b.x - a.x, dy = b.y - a.y, px = p.x - a.x, py = p.y - a.y;
  if ((std::llabs(dx) | std::llabs(dy) | std::llabs(px) | std::llabs(py)) < (Coord{1} << 30)) {
    const std::int64_t o = dx * py - dy * px;
    if (o == 0) return -1;
    if (straddle && ((b.y > a.y) ? (o > 0) : (o < 0))) return 1;
    return 0;
  }
  const i128 o = orient(a, b, p);
  if (o == 0) return -1;
  if (straddle && ((b.y > a.y) ? (o > 0) : (o < 0))) return 1;
  return 0;
}
}  // namespace

bool point_in_polygon(Point p, const std::vector<Point>& poly) {
  bool inside = false;
  const std::size_t n = poly.size();
  for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
    const int e = pip_edge(p, poly[j], poly[i]);
    if (e < 0) return true;
    if (e > 0) inside = !inside;
  }
  return inside;
}

bool point_in_polygon_edges(Point p, const std::vector<Point>& poly, const std::uint32_t* edges, std::size_t count) {
  bool inside = false;
  const std::size_t n = poly.size();
  for (std::size_t k = 0; k < count; ++k) {
    const std::size_t i = edges[k];
    const int e = pip_edge(p, poly[i == 0 ? n - 1 : i - 1], poly[i]);
    if (e < 0) return true;
    if (e > 0) inside = !inside;
  }
  return inside;
}

namespace {
// Calls f(a, b) for every edge of the shape's core (a single point gives one degenerate edge).
template <class F>
bool any_edge(const Shape& s, F&& f) {
  const std::size_t n = s.pts.size();
  if (n == 1) return f(s.pts[0], s.pts[0]);
  for (std::size_t i = 0; i + 1 < n; ++i)
    if (f(s.pts[i], s.pts[i + 1])) return true;
  if (s.closed && n >= 3) return f(s.pts[n - 1], s.pts[0]);
  return false;
}
}  // namespace

bool closer_than(const Shape& a, const Shape& b, Coord clearance) {
  const std::size_t na = a.pts.size(), nb = b.pts.size();
  if (na == 0 || nb == 0) return false;
  if (!a.box.inflated_nonempty(clearance).intersects(b.box)) return false;
  const Coord t = clearance + a.r + b.r;  // distance threshold between cores
  if (t <= 0) {
    // Negative thresholds (deep overlap tests) are not used by DRC; treat as "overlap by more than |t|" = never.
    return false;
  }
  // Exact O(1) fast paths for the most frequent shape pairs: disk-disk, disk-segment, and axis-aligned rects.
  if (na == 1) {
    const Point p = a.pts[0];
    if (nb == 1) {
      const Coord dx = std::llabs(p.x - b.pts[0].x), dy = std::llabs(p.y - b.pts[0].y);
      if (dx >= t || dy >= t) return false;
      if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
      return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
    }
    if (nb == 2) return point_seg_closer(p, b.pts[0], b.pts[1], t);
    if (b.axis_rect) return point_rect_closer(p, b.box.x0 + b.r, b.box.y0 + b.r, b.box.x1 - b.r, b.box.y1 - b.r, t);
  } else if (nb == 1) {
    const Point u = b.pts[0];
    if (na == 2) return point_seg_closer(u, a.pts[0], a.pts[1], t);
    if (a.axis_rect) return point_rect_closer(u, a.box.x0 + a.r, a.box.y0 + a.r, a.box.x1 - a.r, a.box.y1 - a.r, t);
  } else {
    if (b.axis_rect) {
      const Coord rx0 = b.box.x0 + b.r, ry0 = b.box.y0 + b.r, rx1 = b.box.x1 - b.r, ry1 = b.box.y1 - b.r;
      if (a.axis_rect) return box_box_closer(a.box.x0 + a.r, a.box.y0 + a.r, a.box.x1 - a.r, a.box.y1 - a.r, rx0, ry0, rx1, ry1, t);
      if (na == 2 && (a.pts[0].x == a.pts[1].x || a.pts[0].y == a.pts[1].y))
        return box_box_closer(std::min(a.pts[0].x, a.pts[1].x), std::min(a.pts[0].y, a.pts[1].y),
                              std::max(a.pts[0].x, a.pts[1].x), std::max(a.pts[0].y, a.pts[1].y), rx0, ry0, rx1, ry1, t);
    }
    if (a.axis_rect && nb == 2 && (b.pts[0].x == b.pts[1].x || b.pts[0].y == b.pts[1].y)) {
      const Coord rx0 = a.box.x0 + a.r, ry0 = a.box.y0 + a.r, rx1 = a.box.x1 - a.r, ry1 = a.box.y1 - a.r;
      return box_box_closer(std::min(b.pts[0].x, b.pts[1].x), std::min(b.pts[0].y, b.pts[1].y),
                            std::max(b.pts[0].x, b.pts[1].x), std::max(b.pts[0].y, b.pts[1].y), rx0, ry0, rx1, ry1, t);
    }
  }
  // Containment: a core point inside the other polygon means the cores overlap.
  if (a.closed) {
    const Point bp = b.pts[0];
    if (bp.x >= a.box.x0 && bp.x <= a.box.x1 && bp.y >= a.box.y0 && bp.y <= a.box.y1 && point_in_polygon(bp, a.pts)) return true;
  }
  if (b.closed) {
    const Point ap = a.pts[0];
    if (ap.x >= b.box.x0 && ap.x <= b.box.x1 && ap.y >= b.box.y0 && ap.y <= b.box.y1 && point_in_polygon(ap, b.pts)) return true;
  }
  if (na == 1) {
    const Point p = a.pts[0];
    return any_edge(b, [&](Point u, Point v) { return point_seg_closer(p, u, v, t); });
  }
  if (nb == 1) {
    const Point u = b.pts[0];
    return any_edge(a, [&](Point p, Point q) { return point_seg_closer(u, p, q, t); });
  }
  const Box b_near = b.box.inflated(clearance + a.r);
  return any_edge(a, [&](Point p, Point q) {
    const Coord ax0 = std::min(p.x, q.x), ax1 = std::max(p.x, q.x);
    if (ax1 <= b_near.x0 || ax0 >= b_near.x1) return false;
    const Coord ay0 = std::min(p.y, q.y), ay1 = std::max(p.y, q.y);
    if (ay1 <= b_near.y0 || ay0 >= b_near.y1) return false;
    const Coord px0 = ax0 - t, px1 = ax1 + t, py0 = ay0 - t, py1 = ay1 + t;
    return any_edge(b, [&](Point u, Point v) {
      if (std::max(u.x, v.x) <= px0 || std::min(u.x, v.x) >= px1) return false;
      if (std::max(u.y, v.y) <= py0 || std::min(u.y, v.y) >= py1) return false;
      return seg_seg_closer(p, q, u, v, t);
    });
  });
}

bool closer_than_disk(const Shape& a, Point c, Coord r, Coord clearance) {
  // Disk-specialised closer_than: one degenerate edge and no closed interior.
  const Coord t = clearance + a.r + r;
  if (t <= 0 || !a.box.inflated(clearance).intersects(Box{c.x - r, c.y - r, c.x + r, c.y + r})) return false;
  const std::size_t na = a.pts.size();
  if (na == 1) {
    const Coord dx = std::llabs(c.x - a.pts[0].x), dy = std::llabs(c.y - a.pts[0].y);
    if (dx >= t || dy >= t) return false;
    if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
    return static_cast<i128>(dx) * dx + static_cast<i128>(dy) * dy < static_cast<i128>(t) * t;
  }
  if (na == 2) return point_seg_closer(c, a.pts[0], a.pts[1], t);
  if (a.axis_rect) return point_rect_closer(c, a.box.x0 + a.r, a.box.y0 + a.r, a.box.x1 - a.r, a.box.y1 - a.r, t);
  if (a.closed && point_in_polygon(c, a.pts)) return true;
  return any_edge(a, [&](Point p, Point q) { return point_seg_closer(c, p, q, t); });
}

double gap(const Shape& a, const Shape& b) {
  if ((a.closed && point_in_polygon(b.pts[0], a.pts)) || (b.closed && point_in_polygon(a.pts[0], b.pts)))
    return -static_cast<double>(a.r + b.r);
  long double best = 1e30L;
  any_edge(a, [&](Point p, Point q) {
    any_edge(b, [&](Point u, Point v) {
      best = std::min(best, seg_seg_dist(p, q, u, v));
      return false;
    });
    return false;
  });
  return static_cast<double>(best) - static_cast<double>(a.r + b.r);
}

std::vector<Point> arc_points(Point s, Point m, Point e, Coord max_error) {
  // Circle through three points.
  const long double ax = static_cast<long double>(s.x), ay = static_cast<long double>(s.y);
  const long double bx = static_cast<long double>(m.x), by = static_cast<long double>(m.y);
  const long double cx = static_cast<long double>(e.x), cy = static_cast<long double>(e.y);
  const long double d = 2 * (ax * (by - cy) + bx * (cy - ay) + cx * (ay - by));
  if (std::fabs(d) < 1e-6L) return {s, e};  // collinear: a straight segment
  const long double ux = ((ax * ax + ay * ay) * (by - cy) + (bx * bx + by * by) * (cy - ay) + (cx * cx + cy * cy) * (ay - by)) / d;
  const long double uy = ((ax * ax + ay * ay) * (cx - bx) + (bx * bx + by * by) * (ax - cx) + (cx * cx + cy * cy) * (bx - ax)) / d;
  const long double R = std::hypot(ax - ux, ay - uy);
  long double a0 = std::atan2(ay - uy, ax - ux), a1 = std::atan2(by - uy, bx - ux), a2 = std::atan2(cy - uy, cx - ux);
  // Sweep from a0 to a2 passing through a1.
  auto norm = [](long double x) {
    const long double tau = 2 * std::numbers::pi_v<long double>;
    while (x < 0) x += tau;
    while (x >= tau) x -= tau;
    return x;
  };
  long double sweep = norm(a2 - a0);
  if (norm(a1 - a0) > sweep) sweep -= 2 * std::numbers::pi_v<long double>;  // goes the other way
  const long double err = std::max<long double>(static_cast<long double>(max_error), 1.0L);
  const long double step = R > err ? 2 * std::acos(1 - err / R) : std::numbers::pi_v<long double> / 2;
  const int n = std::max(1, static_cast<int>(std::ceil(std::fabs(sweep) / step)));
  std::vector<Point> out;
  out.reserve(static_cast<std::size_t>(n) + 1);
  out.push_back(s);
  for (int i = 1; i < n; ++i) {
    const long double ang = a0 + sweep * i / n;
    out.push_back({kiround(static_cast<double>(ux + R * std::cos(ang))), kiround(static_cast<double>(uy + R * std::sin(ang)))});
  }
  out.push_back(e);
  return out;
}

std::vector<Point> circle_points(Point c, Coord radius, Coord max_error) {
  const long double R = static_cast<long double>(radius);
  const long double err = std::max<long double>(static_cast<long double>(max_error), 1.0L);
  const long double step = R > err ? 2 * std::acos(1 - err / R) : std::numbers::pi_v<long double> / 2;
  const int n = std::max(8, static_cast<int>(std::ceil(2 * std::numbers::pi_v<long double> / step)));
  std::vector<Point> out;
  for (int i = 0; i <= n; ++i) {
    const long double ang = 2 * std::numbers::pi_v<long double> * i / n;
    out.push_back({c.x + kiround(static_cast<double>(R * std::cos(ang))), c.y + kiround(static_cast<double>(R * std::sin(ang)))});
  }
  return out;
}

std::vector<Point> convex_hull(std::vector<Point> pts) {
  std::sort(pts.begin(), pts.end(), [](Point a, Point b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
  pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
  if (pts.size() < 3) return pts;
  std::vector<Point> h(2 * pts.size());
  std::size_t k = 0;
  for (std::size_t i = 0; i < pts.size(); ++i) {
    while (k >= 2 && orient(h[k - 2], h[k - 1], pts[i]) <= 0) --k;
    h[k++] = pts[i];
  }
  for (std::size_t i = pts.size() - 1, t = k + 1; i > 0; --i) {
    while (k >= t && orient(h[k - 2], h[k - 1], pts[i - 1]) <= 0) --k;
    h[k++] = pts[i - 1];
  }
  h.resize(k - 1);
  return h;
}

}  // namespace tmk::geom
