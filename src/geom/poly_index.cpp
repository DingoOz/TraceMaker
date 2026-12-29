// SPDX-License-Identifier: GPL-3.0-or-later
#include "geom/poly_index.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace tmk::geom {

PolygonIndex::PolygonIndex(const std::vector<Point>& pts) : pts_(pts) {
  for (const auto& p : pts_) box_.add(p);
  if (pts_.size() < 3 || box_.empty()) return;
  // About 1 edge per occupied cell on average (finer cell_state_ interior grid and shorter row scans);
  // power-of-two cell size so cell_x/cell_y are a single right shift.
  const double w = static_cast<double>(box_.x1 - box_.x0) + 1, h = static_cast<double>(box_.y1 - box_.y0) + 1;
  const double target = std::max(1.0, static_cast<double>(pts_.size()));
  const std::uint64_t raw_cell = static_cast<std::uint64_t>(std::max<Coord>(65'536, static_cast<Coord>(std::sqrt(w * h / target))));
  const std::uint64_t pow2_cell = std::bit_ceil(raw_cell);
  cell_ = static_cast<Coord>(pow2_cell);
  div_shift_ = std::countr_zero(pow2_cell);
  nx_ = static_cast<int>((static_cast<std::uint64_t>(box_.x1 - box_.x0)) >> div_shift_) + 1;
  ny_ = static_cast<int>((static_cast<std::uint64_t>(box_.y1 - box_.y0)) >> div_shift_) + 1;
  const std::size_t ncells = static_cast<std::size_t>(nx_) * static_cast<std::size_t>(ny_);
  std::vector<std::vector<int>> cells(ncells);
  std::vector<std::vector<Edge>> rows(static_cast<std::size_t>(ny_));
  const std::size_t n = pts_.size();
  for (std::size_t i = 0; i < n; ++i) {
    const Point a = pts_[i], b = pts_[i + 1 < n ? i + 1 : 0];
    const Coord min_x = std::min(a.x, b.x), max_x = std::max(a.x, b.x);
    const int y0 = cell_y(std::min(a.y, b.y)), y1 = cell_y(std::max(a.y, b.y));
    const int x0 = cell_x(min_x), x1 = cell_x(max_x);
    // Row scanline parity never crosses horizontal edges; normalize a.y < b.y for branchless inside().
    if (a.y != b.y) {
      const Edge re = a.y < b.y ? Edge{a, b, min_x, max_x} : Edge{b, a, min_x, max_x};
      for (int y = y0; y <= y1; ++y) rows[static_cast<std::size_t>(y)].push_back(re);
    }
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x)
        cells[static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x)].push_back(static_cast<int>(i));
  }
  // Pack CSR arrays for cells and rows.
  cell_off_.resize(ncells + 1);
  std::size_t total_c = 0;
  for (std::size_t c = 0; c < ncells; ++c) {
    cell_off_[c] = static_cast<std::uint32_t>(total_c);
    total_c += cells[c].size();
  }
  cell_off_[ncells] = static_cast<std::uint32_t>(total_c);
  cell_edges_.resize(total_c);
  cell_edge_ids_.resize(total_c);
  std::size_t pos = 0;
  for (std::size_t c = 0; c < ncells; ++c) {
    for (const int id : cells[c]) {
      const Point a = pts_[static_cast<std::size_t>(id)], b = pts_[static_cast<std::size_t>(id) + 1 < n ? static_cast<std::size_t>(id) + 1 : 0];
      cell_edges_[pos] = {a, b};
      cell_edge_ids_[pos] = id;
      ++pos;
    }
  }
  row_off_.resize(static_cast<std::size_t>(ny_) + 1);
  std::size_t total_r = 0;
  for (int y = 0; y < ny_; ++y) {
    row_off_[static_cast<std::size_t>(y)] = static_cast<std::uint32_t>(total_r);
    total_r += rows[static_cast<std::size_t>(y)].size();
  }
  row_off_[static_cast<std::size_t>(ny_)] = static_cast<std::uint32_t>(total_r);
  row_edges_.resize(total_r);
  pos = 0;
  for (int y = 0; y < ny_; ++y) {
    auto& rv = rows[static_cast<std::size_t>(y)];
    // Sort row edges by max_x descending so inside() can stop immediately once e.max_x < c.x.
    std::sort(rv.begin(), rv.end(), [](const Edge& u, const Edge& v) { return u.max_x > v.max_x; });
    for (const auto& e : rv) row_edges_[pos++] = e;
  }

  // Precompute cell interior state (0 outside, 1 inside, 2 boundary cell with >= 1 edge): any empty cell
  // contains no polygon edge, so all points in it share the parity of its centre.
  cell_state_.assign(ncells, 0);
  std::vector<double> xs;
  for (int y = 0; y < ny_; ++y) {
    const std::size_t roff = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
    bool any_empty = false;
    for (int x = 0; x < nx_; ++x) {
      const std::size_t c = roff + static_cast<std::size_t>(x);
      if (cell_off_[c] != cell_off_[c + 1]) cell_state_[c] = 2;
      else any_empty = true;
    }
    if (!any_empty) continue;
    const Coord y_lo = box_.y0 + static_cast<Coord>(y) * cell_;
    const Coord y_hi = std::min(y_lo + cell_, box_.y1);
    const Coord yc_i = y_lo + (y_hi - y_lo) / 2;
    const double yc = static_cast<double>(yc_i);
    xs.clear();
    const std::uint32_t ra = row_off_[static_cast<std::size_t>(y)], rb = row_off_[static_cast<std::size_t>(y) + 1];
    for (std::uint32_t k = ra; k < rb; ++k) {
      const Edge& e = row_edges_[k];
      if ((e.a.y > yc_i) != (e.b.y > yc_i))
        xs.push_back(static_cast<double>(e.a.x) + (yc - static_cast<double>(e.a.y)) * static_cast<double>(e.b.x - e.a.x) / static_cast<double>(e.b.y - e.a.y));
    }
    std::sort(xs.begin(), xs.end());
    std::size_t xi = 0;
    for (int x = 0; x < nx_; ++x) {
      const std::size_t c = roff + static_cast<std::size_t>(x);
      if (cell_state_[c] == 2) continue;
      const Coord x_lo = box_.x0 + static_cast<Coord>(x) * cell_;
      const Coord x_hi = std::min(x_lo + cell_, box_.x1);
      const double xc = static_cast<double>(x_lo + (x_hi - x_lo) / 2);
      while (xi < xs.size() && xs[xi] <= xc) ++xi;
      cell_state_[c] = static_cast<std::uint8_t>(((xs.size() - xi) & 1u) != 0 ? 1 : 0);
    }
  }
}

int PolygonIndex::cell_x(Coord x) const {
  if (x <= box_.x0) return 0;
  const std::uint64_t q = static_cast<std::uint64_t>(x - box_.x0) >> div_shift_;
  return q >= static_cast<std::uint64_t>(nx_ - 1) ? nx_ - 1 : static_cast<int>(q);
}
int PolygonIndex::cell_y(Coord y) const {
  if (y <= box_.y0) return 0;
  const std::uint64_t q = static_cast<std::uint64_t>(y - box_.y0) >> div_shift_;
  return q >= static_cast<std::uint64_t>(ny_ - 1) ? ny_ - 1 : static_cast<int>(q);
}

// Crossing parity of a ray to +x, over the edges of the point's row (half-open in y). A point on the boundary may
// count either way; it is then at distance 0 and the callers' edge tests decide.
bool PolygonIndex::inside(Point c) const {
  if (pts_.size() < 3 || c.x < box_.x0 || c.x > box_.x1 || c.y < box_.y0 || c.y > box_.y1) return false;
  const int cx = cell_x(c.x), cy = cell_y(c.y);
  const std::uint8_t st = cell_state_[static_cast<std::size_t>(cy) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(cx)];
  if (st < 2) return st != 0;
  bool in = false;
  const std::uint32_t ra = row_off_[static_cast<std::size_t>(cy)], rb = row_off_[static_cast<std::size_t>(cy) + 1];
  const Edge* const edges = row_edges_.data();
  for (std::uint32_t k = ra; k < rb; ++k) {
    const Edge& e = edges[k];
    if (e.max_x < c.x) break;
    if (c.y < e.a.y || c.y >= e.b.y) continue;
    if (e.min_x > c.x) {
      in = !in;
      continue;
    }
    const Coord dx = e.b.x - e.a.x, dy = e.b.y - e.a.y, px = c.x - e.a.x, py = c.y - e.a.y;
    if ((std::llabs(dx) | std::llabs(dy) | std::llabs(px) | std::llabs(py)) < (Coord{1} << 30)) {
      if (dx * py - dy * px > 0) in = !in;
    } else {
      if (orient(e.a, e.b, c) > 0) in = !in;
    }
  }
  return in;
}

bool PolygonIndex::any_edge_closer_disk(Point c, Coord reach) const {
  if (pts_.size() < 3 || reach <= 0) return false;
  if (c.x + reach <= box_.x0 || c.x - reach >= box_.x1 || c.y + reach <= box_.y0 || c.y - reach >= box_.y1) return false;
  const int x0 = cell_x(c.x - reach), x1 = cell_x(c.x + reach), y0 = cell_y(c.y - reach), y1 = cell_y(c.y + reach);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x) {
      const std::size_t ci = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x);
      const std::uint32_t ca = cell_off_[ci], cb = cell_off_[ci + 1];
      for (std::uint32_t k = ca; k < cb; ++k)
        if (point_seg_closer(c, cell_edges_[k].a, cell_edges_[k].b, reach)) return true;
    }
  return false;
}

template <class F>
bool PolygonIndex::near_edges(const Shape& s, Coord reach, F&& f) const {
  const std::size_t m = s.pts.size();
  auto edge = [&](Point p, Point q) {
    const int x0 = cell_x(std::min(p.x, q.x) - reach), x1 = cell_x(std::max(p.x, q.x) + reach);
    const int y0 = cell_y(std::min(p.y, q.y) - reach), y1 = cell_y(std::max(p.y, q.y) + reach);
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) {
        const std::size_t c = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x);
        const std::uint32_t ca = cell_off_[c], cb = cell_off_[c + 1];
        for (std::uint32_t k = ca; k < cb; ++k)
          if (f(p, q, cell_edges_[k].a, cell_edges_[k].b)) return true;
      }
    return false;
  };
  if (m == 1) return edge(s.pts[0], s.pts[0]);
  for (std::size_t i = 0; i + 1 < m; ++i)
    if (edge(s.pts[i], s.pts[i + 1])) return true;
  return s.closed && m >= 3 && edge(s.pts[m - 1], s.pts[0]);
}

bool PolygonIndex::shape_closer(const Shape& s, Coord clearance) const {
  if (pts_.size() < 3 || s.pts.empty()) return false;
  const Coord t = clearance + s.r;
  if (t <= 0 || !s.box.inflated(clearance).intersects(box_)) return false;
  if (s.closed && point_in_polygon(pts_[0], s.pts)) return true;
  if (inside(s.pts[0])) return true;
  if (s.pts.size() == 1) {
    const Point p = s.pts[0];
    return near_edges(s, t, [&](Point, Point, Point a, Point b) { return point_seg_closer(p, a, b, t); });
  }
  return near_edges(s, t, [&](Point p, Point q, Point a, Point b) { return seg_seg_closer(p, q, a, b, t); });
}

double PolygonIndex::shape_gap(const Shape& s, Coord bound) const {
  if ((s.closed && point_in_polygon(pts_[0], s.pts)) || inside(s.pts[0])) return -static_cast<double>(s.r);
  long double best = 1e30L;
  near_edges(s, bound, [&](Point p, Point q, Point a, Point b) {
    best = std::min(best, seg_seg_dist(p, q, a, b));
    return false;
  });
  return static_cast<double>(best) - static_cast<double>(s.r);
}

bool PolygonIndex::disk_closer(Point c, Coord r, Coord clearance) const {
  if (pts_.size() < 3) return false;
  const Coord t = clearance + r;
  const Box disk{c.x - r, c.y - r, c.x + r, c.y + r};
  if (t <= 0 || !disk.inflated(clearance).intersects(box_)) return false;
  if (inside(c)) return true;
  // Edges within reach of the disk.
  const int x0 = cell_x(c.x - t), x1 = cell_x(c.x + t), y0 = cell_y(c.y - t), y1 = cell_y(c.y + t);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x) {
      const std::size_t ci = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x);
      const std::uint32_t ca = cell_off_[ci], cb = cell_off_[ci + 1];
      for (std::uint32_t k = ca; k < cb; ++k)
        if (point_seg_closer(c, cell_edges_[k].a, cell_edges_[k].b, t)) return true;
    }
  return false;
}

void PolygonIndex::edges_in(const Box& near, std::vector<int>& out) const {
  out.clear();
  if (pts_.size() < 3 || !near.intersects(box_)) return;
  const int x0 = cell_x(near.x0), x1 = cell_x(near.x1), y0 = cell_y(near.y0), y1 = cell_y(near.y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x) {
      const std::size_t ci = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x);
      const std::uint32_t ca = cell_off_[ci], cb = cell_off_[ci + 1];
      out.insert(out.end(), cell_edge_ids_.begin() + static_cast<std::ptrdiff_t>(ca),
                 cell_edge_ids_.begin() + static_cast<std::ptrdiff_t>(cb));
    }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
}

}  // namespace tmk::geom
