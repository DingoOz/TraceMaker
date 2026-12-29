// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Bucketed edges of one large closed polygon (a zone fill), so "does this disk touch the polygon?" costs the
// edges near the disk instead of every edge. Exact: the answer equals
// closer_than(Shape::point(c, r), Shape::polygon(pts, 0), clearance) (reference path; tests/test_geom.cpp).
#include <cstdint>
#include <vector>

#include "geom/shape.hpp"

namespace tmk::geom {

class PolygonIndex {
 public:
  PolygonIndex() = default;
  explicit PolygonIndex(const std::vector<Point>& pts);

  // True if the gap between the disk (centre c, radius r) and the polygon is strictly less than `clearance`
  // (clearance + r > 0).
  bool disk_closer(Point c, Coord r, Coord clearance) const;

  // Crossing parity of a ray to +x from `c`; a point on the boundary may count either way (caller's edge test decides).
  bool inside(Point c) const;

  // True if any polygon edge is strictly closer than `reach` to point `c` (reach > 0).
  bool any_edge_closer_disk(Point c, Coord reach) const;

  // Any shape against the polygon. shape_closer(s, clearance) equals closer_than(s, Shape::polygon(pts, 0),
  // clearance); shape_gap(s, bound) equals gap(s, Shape::polygon(pts, 0)) when the two cores are closer than
  // `bound` (the caller knows that from shape_closer). Both visit only the polygon edges near the shape; the
  // linear functions are the reference path (tests/test_geom.cpp).
  bool shape_closer(const Shape& s, Coord clearance) const;
  double shape_gap(const Shape& s, Coord bound) const;

  // Appends sorted, deduplicated polygon edge indices whose bucketed cells overlap `near`.
  void edges_in(const Box& near, std::vector<int>& out) const;

 private:
  struct Seg {
    Point a, b;
  };
  struct Edge {
    Point a, b;
    Coord min_x, max_x;
  };
  // Calls f(p, q, a, b) for every core edge pq of s and every polygon edge ab in a cell within `reach` of pq
  // (an edge may come up more than once); stops and returns true when f does.
  template <class F>
  bool near_edges(const Shape& s, Coord reach, F&& f) const;
  int cell_x(Coord x) const;
  int cell_y(Coord y) const;

  std::vector<Point> pts_;
  Box box_;
  Coord cell_ = 1;
  int div_shift_ = 0;
  int nx_ = 0, ny_ = 0;
  std::vector<std::uint32_t> cell_off_;  // CSR offsets into cell_edges_ and cell_edge_ids_ (nx_ * ny_ + 1)
  std::vector<Seg> cell_edges_;
  std::vector<int> cell_edge_ids_;
  std::vector<std::uint32_t> row_off_;   // CSR offsets into row_edges_ (ny_ + 1)
  std::vector<Edge> row_edges_;          // non-horizontal edges only, normalized so a.y < b.y, sorted by max_x desc
  std::vector<std::uint8_t> cell_state_; // 0 outside, 1 inside, 2 cell contains >= 1 edge (exact test needed)
};

}  // namespace tmk::geom
