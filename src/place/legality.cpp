// SPDX-License-Identifier: GPL-3.0-or-later
#include "place/legality.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace tmk::place {

namespace {
inline Box shift(const Box& b, Point d) { return b.empty() ? b : Box{b.x0 + d.x, b.y0 + d.y, b.x1 + d.x, b.y1 + d.y}; }

inline bool box_box_closer(Coord ax0, Coord ay0, Coord ax1, Coord ay1, Coord bx0, Coord by0, Coord bx1, Coord by1, Coord t) {
  const Coord dx = ax1 < bx0 ? (bx0 - ax1) : (ax0 > bx1 ? (ax0 - bx1) : 0);
  const Coord dy = ay1 < by0 ? (by0 - ay1) : (ay0 > by1 ? (ay0 - by1) : 0);
  if (dx == 0 && dy == 0) return true;
  if (dx >= t || dy >= t) return false;
  if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
  return static_cast<geom::i128>(dx) * dx + static_cast<geom::i128>(dy) * dy < static_cast<geom::i128>(t) * t;
}

inline bool point_rect_closer(Point p, Coord rx0, Coord ry0, Coord rx1, Coord ry1, Coord t) {
  const Coord dx = p.x < rx0 ? (rx0 - p.x) : (p.x > rx1 ? (p.x - rx1) : 0);
  const Coord dy = p.y < ry0 ? (ry0 - p.y) : (p.y > ry1 ? (p.y - ry1) : 0);
  if (dx == 0 && dy == 0) return true;
  if (dx >= t || dy >= t) return false;
  if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
  return static_cast<geom::i128>(dx) * dx + static_cast<geom::i128>(dy) * dy < static_cast<geom::i128>(t) * t;
}

template <class F>
bool any_edge_t(const Shape& s, Point d, F&& f) {
  const std::size_t n = s.pts.size();
  if (n == 1) return f(s.pts[0] + d, s.pts[0] + d);
  for (std::size_t i = 0; i + 1 < n; ++i)
    if (f(s.pts[i] + d, s.pts[i + 1] + d)) return true;
  if (s.closed && n >= 3) return f(s.pts[n - 1] + d, s.pts[0] + d);
  return false;
}
}  // namespace

Placement Placement::initial(const Problem& p) {
  Placement pl;
  for (const auto& pt : p.parts) {
    pl.pos.push_back(pt.pos0);
    pl.rot.push_back(0);
  }
  return pl;
}

bool closer(const Shape& a, Point da, const Shape& b, Point db, Coord clearance) {
  const std::size_t na = a.pts.size(), nb = b.pts.size();
  if (na == 0 || nb == 0) return false;
  const Box ba{a.box.x0 + da.x, a.box.y0 + da.y, a.box.x1 + da.x, a.box.y1 + da.y};
  const Box bb{b.box.x0 + db.x, b.box.y0 + db.y, b.box.x1 + db.x, b.box.y1 + db.y};
  if (bb.x0 > ba.x1 + clearance || bb.x1 < ba.x0 - clearance || bb.y0 > ba.y1 + clearance || bb.y1 < ba.y0 - clearance) return false;
  const Coord t = clearance + a.r + b.r;
  if (t <= 0) return false;
  // Exact O(1) fast paths for disk-disk, disk-segment, disk-rect, rect-rect, and rect-orthogonal-segment.
  if (na == 1) {
    const Point p = a.pts[0] + da;
    if (nb == 1) {
      const Point q = b.pts[0] + db;
      const Coord dx = std::llabs(p.x - q.x), dy = std::llabs(p.y - q.y);
      if (dx >= t || dy >= t) return false;
      if ((dx | dy | t) < (Coord{1} << 30)) return dx * dx + dy * dy < t * t;
      return static_cast<geom::i128>(dx) * dx + static_cast<geom::i128>(dy) * dy < static_cast<geom::i128>(t) * t;
    }
    if (nb == 2) return geom::point_seg_closer(p, b.pts[0] + db, b.pts[1] + db, t);
    if (b.axis_rect) return point_rect_closer(p, bb.x0 + b.r, bb.y0 + b.r, bb.x1 - b.r, bb.y1 - b.r, t);
  } else if (nb == 1) {
    const Point u = b.pts[0] + db;
    if (na == 2) return geom::point_seg_closer(u, a.pts[0] + da, a.pts[1] + da, t);
    if (a.axis_rect) return point_rect_closer(u, ba.x0 + a.r, ba.y0 + a.r, ba.x1 - a.r, ba.y1 - a.r, t);
  } else {
    if (b.axis_rect) {
      const Coord rx0 = bb.x0 + b.r, ry0 = bb.y0 + b.r, rx1 = bb.x1 - b.r, ry1 = bb.y1 - b.r;
      if (a.axis_rect) return box_box_closer(ba.x0 + a.r, ba.y0 + a.r, ba.x1 - a.r, ba.y1 - a.r, rx0, ry0, rx1, ry1, t);
      if (na == 2 && (a.pts[0].x == a.pts[1].x || a.pts[0].y == a.pts[1].y)) {
        const Point p0 = a.pts[0] + da, p1 = a.pts[1] + da;
        return box_box_closer(std::min(p0.x, p1.x), std::min(p0.y, p1.y), std::max(p0.x, p1.x), std::max(p0.y, p1.y), rx0, ry0, rx1, ry1, t);
      }
    }
    if (a.axis_rect && nb == 2 && (b.pts[0].x == b.pts[1].x || b.pts[0].y == b.pts[1].y)) {
      const Coord rx0 = ba.x0 + a.r, ry0 = ba.y0 + a.r, rx1 = ba.x1 - a.r, ry1 = ba.y1 - a.r;
      const Point q0 = b.pts[0] + db, q1 = b.pts[1] + db;
      return box_box_closer(std::min(q0.x, q1.x), std::min(q0.y, q1.y), std::max(q0.x, q1.x), std::max(q0.y, q1.y), rx0, ry0, rx1, ry1, t);
    }
  }
  if (a.closed) {
    const Point bp = b.pts[0] + db - da;
    if (bp.x >= a.box.x0 && bp.x <= a.box.x1 && bp.y >= a.box.y0 && bp.y <= a.box.y1 && geom::point_in_polygon(bp, a.pts)) return true;
  }
  if (b.closed) {
    const Point ap = a.pts[0] + da - db;
    if (ap.x >= b.box.x0 && ap.x <= b.box.x1 && ap.y >= b.box.y0 && ap.y <= b.box.y1 && geom::point_in_polygon(ap, b.pts)) return true;
  }
  if (na == 1) {
    const Point p = a.pts[0] + da;
    return any_edge_t(b, db, [&](Point u, Point v) { return geom::point_seg_closer(p, u, v, t); });
  }
  if (nb == 1) {
    const Point u = b.pts[0] + db;
    return any_edge_t(a, da, [&](Point p, Point q) { return geom::point_seg_closer(u, p, q, t); });
  }
  return any_edge_t(a, da, [&](Point p, Point q) {
    return any_edge_t(b, db, [&](Point u, Point v) { return geom::seg_seg_closer(p, q, u, v, t); });
  });
}

// ---------------------------------------------------------------------------------------------- Legality

void Legality::PolyBand::build(const std::vector<Point>& poly) {
  box = Box{};
  is_rect = false;
  nbands = 0;
  start.clear();
  edges.clear();
  if (poly.empty()) return;
  for (const Point& pt : poly) box.add(pt);
  is_rect = poly.size() == 4 &&
            ((poly[0].x == poly[1].x && poly[1].y == poly[2].y && poly[2].x == poly[3].x && poly[3].y == poly[0].y &&
              poly[0].y != poly[1].y && poly[1].x != poly[2].x) ||
             (poly[0].y == poly[1].y && poly[1].x == poly[2].x && poly[2].y == poly[3].y && poly[3].x == poly[0].x &&
              poly[0].x != poly[1].x && poly[1].y != poly[2].y));
  if (is_rect || poly.size() < 8) return;
  oy = box.y0;
  const std::uint64_t span = static_cast<std::uint64_t>(std::max<Coord>(box.y1 - box.y0, 1));
  std::uint64_t bh = std::bit_floor(std::max<std::uint64_t>(1, span / 128));
  while ((span >> std::countr_zero(bh)) + 1 > 512) bh <<= 1;
  shift = std::countr_zero(bh);
  nbands = static_cast<int>(span >> shift) + 1;
  std::vector<std::uint32_t> counts(z(nbands), 0);
  const std::size_t n = poly.size();
  for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
    const Coord ylo = std::min(poly[j].y, poly[i].y);
    const Coord yhi = std::max(poly[j].y, poly[i].y);
    const int b0 = static_cast<int>(static_cast<std::uint64_t>(ylo - oy) >> shift);
    const int b1 = static_cast<int>(static_cast<std::uint64_t>(yhi - oy) >> shift);
    for (int b = b0; b <= b1; ++b) ++counts[z(b)];
  }
  start.resize(z(nbands) + 1, 0);
  for (int b = 0; b < nbands; ++b) start[z(b) + 1] = start[z(b)] + counts[z(b)];
  edges.resize(start[z(nbands)]);
  std::vector<std::uint32_t> cur = start;
  for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
    const Coord ylo = std::min(poly[j].y, poly[i].y);
    const Coord yhi = std::max(poly[j].y, poly[i].y);
    const int b0 = static_cast<int>(static_cast<std::uint64_t>(ylo - oy) >> shift);
    const int b1 = static_cast<int>(static_cast<std::uint64_t>(yhi - oy) >> shift);
    for (int b = b0; b <= b1; ++b) edges[cur[z(b)]++] = static_cast<std::uint32_t>(i);
  }
}

bool Legality::PolyBand::contains(Point q, const std::vector<Point>& poly) const {
  if (q.x < box.x0 || q.x > box.x1 || q.y < box.y0 || q.y > box.y1) return false;
  if (is_rect) return true;
  if (nbands == 0) return geom::point_in_polygon(q, poly);
  const std::size_t row = static_cast<std::size_t>(static_cast<std::uint64_t>(q.y - oy) >> shift);
  return geom::point_in_polygon_edges(q, poly, edges.data() + start[row], start[row + 1] - start[row]);
}

bool Legality::in_board(Point q) const {
  if (p_.outline.empty()) return true;
  if (!outline_band_.contains(q, p_.outline)) return false;
  for (std::size_t i = 0; i < p_.cutouts.size(); ++i)
    if (cutout_bands_[i].contains(q, p_.cutouts[i])) return false;
  return true;
}

Legality::Legality(const Problem& p) : p_(p) {
  const Box r = p.region.inflated(20'000'000);
  const double area = static_cast<double>(r.x1 - r.x0) * static_cast<double>(r.y1 - r.y0);
  cell_ = std::max<Coord>(2'000'000, static_cast<Coord>(std::sqrt(area / 16384.0)));
  cell_div_ = index::FastDivU64(static_cast<std::uint64_t>(cell_));
  ox_ = r.x0;
  oy_ = r.y0;
  nx_ = static_cast<int>((r.x1 - r.x0) / cell_) + 1;
  ny_ = static_cast<int>((r.y1 - r.y0) / cell_) + 1;
  cells_.assign(z(nx_ * ny_), {});
  pos_.assign(p.parts.size(), Point{});
  rot_.assign(p.parts.size(), 0);
  present_.assign(p.parts.size(), 0);
  stamp_.assign(std::max(p.parts.size(), std::size_t{1}), 0);
  for (const auto& e : p.edges)
    for (std::size_t k = 0; k + 1 < e.pts.size(); ++k) segs_.push_back(Shape::segment(e.pts[k], e.pts[k + 1], 0));
  edge_segs_ = segs_.size();
  for (const auto& e : p.margins)
    for (std::size_t k = 0; k + 1 < e.pts.size(); ++k) segs_.push_back(Shape::segment(e.pts[k], e.pts[k + 1], e.r));
  reach_ = std::max({p.clearance, kThroughMargin, kThroughThrough, p.max_need});
  fixed_cells_.assign(z(nx_ * ny_), {});
  for (std::size_t i = 0; i < p.fixed_copper.size(); ++i) {
    int x0, y0, x1, y1;
    cells_of(p.fixed_copper[i].s.box, x0, y0, x1, y1);
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) fixed_cells_[z(y * nx_ + x)].push_back(static_cast<int>(i));
  }
  seg_cells_.assign(z(nx_ * ny_), {});
  for (std::size_t i = 0; i < segs_.size(); ++i) {
    int x0, y0, x1, y1;
    cells_of(segs_[i].box, x0, y0, x1, y1);
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) seg_cells_[z(y * nx_ + x)].push_back(static_cast<int>(i));
  }
  outline_band_.build(p.outline);
  cutout_bands_.resize(p.cutouts.size());
  for (std::size_t i = 0; i < p.cutouts.size(); ++i) cutout_bands_[i].build(p.cutouts[i]);
}

void Legality::cells_of(const Box& b, int& cx0, int& cy0, int& cx1, int& cy1) const {
  auto axis = [&](Coord d, int n) -> int {
    if (d <= 0) return 0;
    const std::uint64_t c = cell_div_(static_cast<std::uint64_t>(d));
    return c >= static_cast<std::uint64_t>(n) ? n - 1 : static_cast<int>(c);
  };
  cx0 = axis(b.x0 - ox_, nx_);
  cx1 = axis(b.x1 - ox_, nx_);
  cy0 = axis(b.y0 - oy_, ny_);
  cy1 = axis(b.y1 - oy_, ny_);
}

bool Legality::inside_ok(int part, Point pos, int rot, bool lenient) const {
  const PartGeom& g = p_.parts[z(part)].geom[z(rot)];
  const Box eb = shift(lenient ? g.edge_box.inflated(-p_.edge_clearance) : g.edge_box, pos);
  const Box& rg = p_.region;
  if (eb.x0 < rg.x0 || eb.y0 < rg.y0 || eb.x1 > rg.x1 || eb.y1 > rg.y1) return false;
  // Margin pieces (after edge_segs_) count for pad copper only, as in KiCad's copper-to-edge check (D192).
  auto near_edge = [&](const Shape& s, Coord c, bool margins) {
    int x0, y0, x1, y1;
    cells_of(shift(s.box, pos).inflated(c), x0, y0, x1, y1);
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x)
        for (int si : seg_cells_[z(y * nx_ + x)])
          if ((margins || z(si) < edge_segs_) && closer(segs_[z(si)], Point{}, s, pos, c)) return true;
    return false;
  };
  for (int s = 0; s < 2; ++s) {
    for (const Shape& cy : g.cy_in[z(s)]) {
      if (!in_board(cy.pts[0] + pos)) return false;
      if (near_edge(cy, 1, false)) return false;
    }
    for (const Shape& cy : g.cy[z(s)])
      for (const auto& k : p_.keepouts)
        if (k.side[s] && closer(k.poly, Point{}, cy, pos, 1)) return false;
  }
  const Coord ec = lenient ? 1 : std::max<Coord>(p_.edge_clearance, 1);
  for (const auto& pd : g.pads) {
    if (!in_board(pd.pts[0] + pos)) return false;
    if (near_edge(pd, ec, !lenient)) return false;
  }
  // Fixed board copper (tracks, vias, copper graphics and text).
  if (!lenient)
    for (const auto& cs : g.copper) {
      int x0, y0, x1, y1;
      cells_of(shift(cs.s.box, pos).inflated(p_.max_need), x0, y0, x1, y1);
      for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
          for (int fi : fixed_cells_[z(y * nx_ + x)])
            if (copper_conflict(cs, pos, p_.fixed_copper[z(fi)], Point{})) return false;
    }
  return true;
}

bool copper_conflict(const CopperShape& a, Point pa, const CopperShape& b, Point pb) {
  if (!(a.layers & b.layers)) return false;
  if (a.net == b.net && a.net != 0) return false;  // same net: no clearance (KiCad)
  return closer(a.s, pa, b.s, pb, std::max<Coord>(std::max(a.need, b.need), 1));
}

bool Legality::pair_conflict(int a, Point pa, int ra, int b, Point pb, int rb) const {
  return pair_test(a, pa, ra, b, pb, rb, Test::All);
}

bool Legality::hard_conflict(int a, Point pa, int ra, int b, Point pb, int rb) const {
  return pair_test(a, pa, ra, b, pb, rb, Test::Hard);
}

bool Legality::courtyards_overlap(int a, Point pa, int ra, int b, Point pb, int rb) const {
  return pair_test(a, pa, ra, b, pb, rb, Test::Courtyards);
}

bool Legality::pair_test(int a, Point pa, int ra, int b, Point pb, int rb, Test test) const {
  const PartGeom& ga = p_.parts[z(a)].geom[z(ra)];
  const PartGeom& gb = p_.parts[z(b)].geom[z(rb)];
  const Coord reach = reach_;
  if (!shift(ga.body, pa).inflated(reach).intersects(shift(gb.body, pb))) return false;
  const Coord c = test == Test::Courtyards ? 1 : std::max<Coord>(p_.clearance, 1);
  // A copper-only part (ExtractOptions::copper_only) is tested by its holes and copper alone.
  const bool outlines = !p_.parts[z(a)].copper_only && !p_.parts[z(b)].copper_only;
  if (outlines && test != Test::Hard)
    for (int s = 0; s < 2; ++s)
      for (const Shape& u : ga.cy[z(s)])
        for (const Shape& v : gb.cy[z(s)])
          if (closer(u, pa, v, pb, c)) return true;
  if (test == Test::Courtyards) return false;
  for (const auto& t : ga.through) {
    if (outlines)
      for (int s = 0; s < 2; ++s)
        for (const Shape& v : gb.cy[z(s)])
          if (closer(t, pa, v, pb, kThroughMargin)) return true;
    for (const auto& u : gb.through)
      if (closer(t, pa, u, pb, kThroughThrough)) return true;
  }
  if (outlines)
    for (const auto& t : gb.through)
      for (int s = 0; s < 2; ++s)
        for (const Shape& v : ga.cy[z(s)])
          if (closer(t, pb, v, pa, kThroughMargin)) return true;
  // Copper of different parts (pads outside courtyards, large net-class clearances).
  if (!ga.copper.empty() && !gb.copper.empty() && shift(ga.copper_box, pa).inflated(p_.max_need).intersects(shift(gb.copper_box, pb)))
    for (const auto& u : ga.copper) {
      if (!shift(u.s.box, pa).inflated(p_.max_need).intersects(shift(gb.copper_box, pb))) continue;
      for (const auto& v : gb.copper)
        if (copper_conflict(u, pa, v, pb)) return true;
    }
  return false;
}

void Legality::clear() {
  for (auto& c : cells_) c.clear();
  std::fill(present_.begin(), present_.end(), 0);
}

void Legality::reset(const Placement& pl) {
  clear();
  for (std::size_t i = 0; i < p_.parts.size(); ++i) insert(static_cast<int>(i), pl.pos[i], pl.rot[i]);
}

void Legality::insert(int part, Point pos, int rot) {
  if (present_[z(part)]) remove(part);
  pos_[z(part)] = pos;
  rot_[z(part)] = static_cast<std::uint8_t>(rot);
  present_[z(part)] = 1;
  int x0, y0, x1, y1;
  cells_of(shift(p_.parts[z(part)].geom[z(rot)].body, pos), x0, y0, x1, y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x) cells_[z(y * nx_ + x)].push_back(part);
}

void Legality::remove(int part) {
  if (!present_[z(part)]) return;
  present_[z(part)] = 0;
  int x0, y0, x1, y1;
  cells_of(shift(p_.parts[z(part)].geom[rot_[z(part)]].body, pos_[z(part)]), x0, y0, x1, y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x) {
      auto& c = cells_[z(y * nx_ + x)];
      c.erase(std::find(c.begin(), c.end(), part));
    }
}

void Legality::neighbours(const Box& box, std::vector<int>& out) const {
  if (++epoch_ == 0) {
    std::fill(stamp_.begin(), stamp_.end(), 0);
    epoch_ = 1;
  }
  int x0, y0, x1, y1;
  cells_of(box, x0, y0, x1, y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x)
      for (int q : cells_[z(y * nx_ + x)]) {
        if (stamp_[z(q)] == epoch_) continue;
        stamp_[z(q)] = epoch_;
        out.push_back(q);
      }
}

int Legality::find_conflict(int part, Point pos, int rot, int skip1, int skip2) const {
  const Coord reach = reach_;
  if (++epoch_ == 0) {
    std::fill(stamp_.begin(), stamp_.end(), 0);
    epoch_ = 1;
  }
  int x0, y0, x1, y1;
  cells_of(shift(p_.parts[z(part)].geom[z(rot)].body, pos).inflated(reach), x0, y0, x1, y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x)
      for (int q : cells_[z(y * nx_ + x)]) {
        if (q == part || q == skip1 || q == skip2 || stamp_[z(q)] == epoch_) continue;
        stamp_[z(q)] = epoch_;
        if (pair_conflict(part, pos, rot, q, pos_[z(q)], rot_[z(q)])) return q;
      }
  return -1;
}

void Legality::conflicts(int part, Point pos, int rot, std::vector<int>& out) const {
  const Coord reach = reach_;
  if (++epoch_ == 0) {
    std::fill(stamp_.begin(), stamp_.end(), 0);
    epoch_ = 1;
  }
  int x0, y0, x1, y1;
  cells_of(shift(p_.parts[z(part)].geom[z(rot)].body, pos).inflated(reach), x0, y0, x1, y1);
  for (int y = y0; y <= y1; ++y)
    for (int x = x0; x <= x1; ++x)
      for (int q : cells_[z(y * nx_ + x)]) {
        if (q == part || stamp_[z(q)] == epoch_) continue;
        stamp_[z(q)] = epoch_;
        if (pair_conflict(part, pos, rot, q, pos_[z(q)], rot_[z(q)])) out.push_back(q);
      }
  std::sort(out.begin(), out.end());
}

// ------------------------------------------------------------------------------------------------ Raster

namespace {
// Raster sides a copper shape touches: F.Cu → 0, B.Cu → 1, inner layers only → both.
int copper_sides(const Problem& p, model::LayerMask layers) {
  const model::LayerMask front = 1, back = model::LayerMask{1} << (p.copper_layers - 1);
  int s = ((layers & front) ? 1 : 0) | ((layers & back) ? 2 : 0);
  return s ? s : 3;
}
}  // namespace

Raster::Raster(const Problem& p, Coord cell) : p_(p), h_(cell), h_div_(static_cast<std::uint64_t>(cell)) {
  const Box r = p.region.inflated(1'000'000);
  ox_ = r.x0;
  oy_ = r.y0;
  nx_ = static_cast<int>((r.x1 - r.x0) / h_) + 1;
  ny_ = static_cast<int>((r.y1 - r.y0) / h_) + 1;
  max_x_ = ox_ + static_cast<Coord>(nx_) * h_;
  max_y_ = oy_ + static_cast<Coord>(ny_) * h_;
  infl_ = std::max(p.clearance, kThroughMargin) + 1;
  tinfl_ = std::max(kThroughThrough, kThroughMargin) + 1;
  cinfl_ = std::max({p.max_need, p.clearance, kThroughMargin, kThroughThrough}) + 1;
  occ_dirty_y_[0] = occ_dirty_y_[1] = ny_;
  const std::size_t n = z(nx_) * z(ny_);
  for (int s = 0; s < 2; ++s) {
    blocked_[s].assign(n, 1);
    occ_[s].assign(n, 0);
  }
  // Inside-board cells: centre inside (even-odd over outline and cut-outs) and no edge through the cell.
  std::vector<std::uint8_t> inside(n, 0);
  if (p.outline.empty()) {
    for (int y = 0; y < ny_; ++y)
      for (int x = 0; x < nx_; ++x) {
        const Coord cx0 = ox_ + x * h_, cy0 = oy_ + y * h_;
        if (cx0 >= p.region.x0 && cy0 >= p.region.y0 && cx0 + h_ <= p.region.x1 && cy0 + h_ <= p.region.y1) inside[z(y * nx_ + x)] = 1;
      }
  } else {
    std::vector<const std::vector<Point>*> loops{&p.outline};
    for (const auto& c : p.cutouts) loops.push_back(&c);
    std::vector<double> xs;
    for (int y = 0; y < ny_; ++y) {
      const double yc = static_cast<double>(oy_) + (y + 0.5) * static_cast<double>(h_);
      xs.clear();
      for (const auto* l : loops)
        for (std::size_t i = 0, j = l->size() - 1; i < l->size(); j = i++) {
          const Point a = (*l)[j], b = (*l)[i];
          const double ay = static_cast<double>(a.y), by = static_cast<double>(b.y);
          if ((ay > yc) != (by > yc))
            xs.push_back(static_cast<double>(a.x) + (yc - ay) * static_cast<double>(b.x - a.x) / (by - ay));
        }
      std::sort(xs.begin(), xs.end());
      for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
        const double x0 = (xs[k] - static_cast<double>(ox_)) / static_cast<double>(h_) - 0.5;
        const double x1 = (xs[k + 1] - static_cast<double>(ox_)) / static_cast<double>(h_) - 0.5;
        for (int x = std::max(0, static_cast<int>(std::ceil(x0))); x <= std::min(nx_ - 1, static_cast<int>(std::floor(x1))); ++x)
          inside[z(y * nx_ + x)] = 1;
      }
    }
  }
  // Cells an edge passes through (samples every h/2, 3x3 neighbourhood: conservative).
  auto mark_path = [&](const std::vector<Point>& pts, bool closed, std::vector<std::uint8_t>& m, std::uint8_t v, int rc = 1) {
    const std::size_t k = pts.size();
    for (std::size_t i = 0; i + (closed ? 0 : 1) < k; ++i) {
      const Point a = pts[i], b = pts[(i + 1) % k];
      const double len = std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
      const int steps = std::max(1, static_cast<int>(std::ceil(len / (static_cast<double>(h_) / 2))));
      for (int t = 0; t <= steps; ++t) {
        const double f = static_cast<double>(t) / steps;
        const double px = static_cast<double>(a.x) + f * static_cast<double>(b.x - a.x);
        const double py = static_cast<double>(a.y) + f * static_cast<double>(b.y - a.y);
        const int cx = static_cast<int>(std::floor((px - static_cast<double>(ox_)) / static_cast<double>(h_)));
        const int cy = static_cast<int>(std::floor((py - static_cast<double>(oy_)) / static_cast<double>(h_)));
        for (int dy = -rc; dy <= rc; ++dy)
          for (int dx = -rc; dx <= rc; ++dx) {
            const int x = cx + dx, y = cy + dy;
            if (x >= 0 && y >= 0 && x < nx_ && y < ny_) m[z(y * nx_ + x)] = v;
          }
      }
    }
  };
  for (const auto& e : p.edges) mark_path(e.pts, false, inside, 0);
  // Margin pieces with their stroke (the exact test holds pads off them; here any part near one is "maybe illegal").
  for (const auto& e : p.margins) mark_path(e.pts, false, inside, 0, 1 + static_cast<int>(e.r / h_));
  for (int s = 0; s < 2; ++s) {
    for (std::size_t i = 0; i < n; ++i) blocked_[s][i] = inside[i] ? 0 : 1;
  }
  // Keepouts: cells whose centre is inside, or that an edge of the keepout crosses.
  for (const auto& k : p.keepouts) {
    for (int s = 0; s < 2; ++s)
      if (k.side[s]) has_keep_[s] = true;
  }
  for (int s = 0; s < 2; ++s)
    if (has_keep_[s]) keep_[s].assign(n, 0);
  for (const auto& k : p.keepouts) {
    if (!k.side[0] && !k.side[1]) continue;
    std::vector<std::uint8_t> m(n, 0);
    const Box kb = k.poly.box;
    for (int y = 0; y < ny_; ++y)
      for (int x = 0; x < nx_; ++x) {
        const Point c{ox_ + x * h_ + h_ / 2, oy_ + y * h_ + h_ / 2};
        if (c.x < kb.x0 || c.x > kb.x1 || c.y < kb.y0 || c.y > kb.y1) continue;
        if (geom::point_in_polygon(c, k.poly.pts)) m[z(y * nx_ + x)] = 1;
      }
    mark_path(k.poly.pts, true, m, 1);
    for (int s = 0; s < 2; ++s)
      if (k.side[s])
        for (std::size_t i = 0; i < n; ++i) keep_[s][i] = static_cast<std::uint16_t>(keep_[s][i] | m[i]);
  }
  for (const auto& cs : p.fixed_copper) {
    const int sides = copper_sides(p, cs.layers);
    for (int s = 0; s < 2; ++s)
      if (sides & (1 << s)) has_fixed_[s] = true;
  }
  for (int s = 0; s < 2; ++s)
    if (has_fixed_[s]) fixed_[s].assign(n, 0);
  for (const auto& cs : p.fixed_copper) {
    const int sides = copper_sides(p, cs.layers);
    for (int s = 0; s < 2; ++s)
      if (sides & (1 << s)) bump(fixed_[s], cs.s.box, 1);
  }
  // blocked_[0] and blocked_[1] are identical: build sat_blocked_[0] and copy into [1].
  build_sat(blocked_[0], sat_blocked_[0]);
  sat_blocked_[1] = sat_blocked_[0];
  for (int s = 0; s < 2; ++s) {
    if (has_keep_[s]) build_sat(keep_[s], sat_keep_[s]);
    if (has_fixed_[s]) build_sat(fixed_[s], sat_fixed_[s]);
  }
}

bool Raster::range(const Box& b, int& x0, int& y0, int& x1, int& y1) const {
  if (!in_bounds(b)) return false;
  x0 = static_cast<int>(h_div_(static_cast<std::uint64_t>(b.x0 - ox_)));
  y0 = static_cast<int>(h_div_(static_cast<std::uint64_t>(b.y0 - oy_)));
  x1 = static_cast<int>(h_div_(static_cast<std::uint64_t>(b.x1 - ox_)));
  y1 = static_cast<int>(h_div_(static_cast<std::uint64_t>(b.y1 - oy_)));
  return true;
}

bool Raster::any(const std::vector<std::uint16_t>& g, const Box& b) const {
  int x0, y0, x1, y1;
  if (!range(b, x0, y0, x1, y1)) return true;
  for (int y = y0; y <= y1; ++y) {
    const std::uint16_t* row = g.data() + z(y * nx_);
    for (int x = x0; x <= x1; ++x)
      if (row[x]) return true;
  }
  return false;
}

void Raster::build_sat(const std::vector<std::uint16_t>& g, std::vector<std::int32_t>& sat) const {
  const std::size_t w = z(nx_) + 1;
  sat.assign(w * (z(ny_) + 1), 0);
  build_sat_from(g, sat, 0);
}

void Raster::build_sat_from(const std::vector<std::uint16_t>& g, std::vector<std::int32_t>& sat, int start_y) const {
  const std::size_t w = z(nx_) + 1;
  const std::size_t nx = z(nx_);
  const std::uint16_t* const gdata = g.data();
  std::int32_t* const sdata = sat.data();
  for (int y = start_y; y < ny_; ++y) {
    const std::uint16_t* const grow = gdata + z(y) * nx;
    const std::int32_t* const prev = sdata + z(y) * w;
    std::int32_t* const cur = sdata + (z(y) + 1) * w;
    std::int32_t row = 0;
    for (std::size_t x = 0; x < nx; ++x) {
      row += grow[x] != 0 ? 1 : 0;
      cur[x + 1] = prev[x + 1] + row;
    }
  }
}

bool Raster::any_sat(const std::vector<std::int32_t>& sat, const Box& b) const {
  int x0, y0, x1, y1;
  if (!range(b, x0, y0, x1, y1)) return true;
  const std::size_t w = z(nx_) + 1;
  const std::int32_t* const s = sat.data();
  const std::int32_t sum = s[(z(y1) + 1) * w + z(x1) + 1] - s[z(y0) * w + z(x1) + 1] - s[(z(y1) + 1) * w + z(x0)] + s[z(y0) * w + z(x0)];
  return sum > 0;
}

int Raster::bump(std::vector<std::uint16_t>& g, const Box& b, int delta) {
  auto cl = [&](Coord d, int n) -> int {
    if (d <= 0) return 0;
    const std::uint64_t c = h_div_(static_cast<std::uint64_t>(d));
    return c >= static_cast<std::uint64_t>(n) ? n - 1 : static_cast<int>(c);
  };
  const int x0 = cl(b.x0 - ox_, nx_), x1 = cl(b.x1 - ox_, nx_);
  const int y0 = cl(b.y0 - oy_, ny_), y1 = cl(b.y1 - oy_, ny_);
  for (int y = y0; y <= y1; ++y) {
    std::uint16_t* const row = g.data() + z(y) * z(nx_);
    for (int x = x0; x <= x1; ++x) row[x] = static_cast<std::uint16_t>(row[x] + delta);
  }
  return y0;
}

void Raster::add(int part, Point pos, int rot, int delta) {
  const PartGeom& g = p_.parts[z(part)].geom[z(rot)];
  for (int s = 0; s < 2; ++s)
    for (const Shape& cy : g.cy[z(s)]) {
      has_occ_[s] = true;
      const int y0 = bump(occ_[s], shift(cy.box, pos), delta);
      if (y0 < occ_dirty_y_[s]) occ_dirty_y_[s] = y0;
    }
  for (const auto& t : g.through)
    for (int s = 0; s < 2; ++s) {
      has_occ_[s] = true;
      const int y0 = bump(occ_[s], shift(t.box, pos), delta);
      if (y0 < occ_dirty_y_[s]) occ_dirty_y_[s] = y0;
    }
  for (const auto& cs : g.copper) {
    const int sides = copper_sides(p_, cs.layers);
    for (int s = 0; s < 2; ++s)
      if (sides & (1 << s)) {
        has_occ_[s] = true;
        const int y0 = bump(occ_[s], shift(cs.s.box, pos), delta);
        if (y0 < occ_dirty_y_[s]) occ_dirty_y_[s] = y0;
      }
  }
}

bool Raster::free(int part, Point pos, int rot) const {
  for (int s = 0; s < 2; ++s) {
    if (has_occ_[s] && occ_dirty_y_[s] < ny_) {
      if (sat_occ_[s].empty()) {
        sat_occ_[s].assign((z(nx_) + 1) * (z(ny_) + 1), 0);
        occ_dirty_y_[s] = 0;
      }
      build_sat_from(occ_[s], sat_occ_[s], occ_dirty_y_[s]);
      occ_dirty_y_[s] = ny_;
    }
  }
  return free_sat(part, pos, rot);
}

bool Raster::free_sat(int part, Point pos, int rot) const {
  const PartGeom& g = p_.parts[z(part)].geom[z(rot)];
  if (!g.cy[0].empty() || !g.cy[1].empty()) {
    if (any_sat(sat_blocked_[0], shift(g.edge_box, pos))) return false;
    for (int s = 0; s < 2; ++s) {
      if (g.cy[z(s)].empty()) continue;
      const bool hk = has_keep_[s], ho = has_occ_[s];
      for (const Shape& cy : g.cy[z(s)]) {
        const Box cb = shift(cy.box, pos);
        if (hk ? any_sat(sat_keep_[s], cb) : !in_bounds(cb)) return false;
        const Box ib = cb.inflated_nonempty(infl_);
        if (ho ? any_sat(sat_occ_[s], ib) : !in_bounds(ib)) return false;
      }
    }
  }
  for (const auto& t : g.through) {
    const Box tb = shift(t.box, pos).inflated_nonempty(tinfl_);
    for (int s = 0; s < 2; ++s)
      if (has_occ_[s] ? any_sat(sat_occ_[s], tb) : !in_bounds(tb)) return false;
  }
  for (const auto& cs : g.copper) {
    const int sides = copper_sides(p_, cs.layers);
    const Box cb = shift(cs.s.box, pos).inflated_nonempty(cinfl_);
    for (int s = 0; s < 2; ++s)
      if ((sides & (1 << s)) &&
          ((has_occ_[s] ? any_sat(sat_occ_[s], cb) : !in_bounds(cb)) ||
           (has_fixed_[s] ? any_sat(sat_fixed_[s], cb) : !in_bounds(cb))))
        return false;
  }
  return true;
}

bool Raster::free_reference(int part, Point pos, int rot) const { return free_impl(part, pos, rot, false); }

bool Raster::free_impl(int part, Point pos, int rot, bool sat) const {
  const PartGeom& g = p_.parts[z(part)].geom[z(rot)];
  auto hit = [&](const std::vector<std::uint16_t>& grid, const std::vector<std::int32_t>& s, bool non_empty, const Box& b) {
    if (!non_empty) return !in_bounds(b);
    return sat ? any_sat(s, b) : any(grid, b);
  };
  for (int s = 0; s < 2; ++s) {
    if (g.cy[z(s)].empty()) continue;
    if (hit(blocked_[s], sat_blocked_[s], true, shift(g.edge_box, pos))) return false;
    for (const Shape& cy : g.cy[z(s)]) {
      const Box cb = shift(cy.box, pos);
      if (hit(keep_[s], sat_keep_[s], has_keep_[s], cb) || hit(occ_[s], sat_occ_[s], has_occ_[s], cb.inflated_nonempty(infl_))) return false;
    }
  }
  for (const auto& t : g.through) {
    const Box tb = shift(t.box, pos).inflated_nonempty(tinfl_);
    for (int s = 0; s < 2; ++s)
      if (hit(occ_[s], sat_occ_[s], has_occ_[s], tb)) return false;
  }
  // Copper: against every other part's copper and the fixed board copper, with the largest clearance.
  for (const auto& cs : g.copper) {
    const int sides = copper_sides(p_, cs.layers);
    const Box cb = shift(cs.s.box, pos).inflated_nonempty(cinfl_);
    for (int s = 0; s < 2; ++s)
      if ((sides & (1 << s)) &&
          (hit(occ_[s], sat_occ_[s], has_occ_[s], cb) || hit(fixed_[s], sat_fixed_[s], has_fixed_[s], cb)))
        return false;
  }
  return true;
}

double Raster::inside_fraction(int side) const {
  std::size_t k = 0;
  for (auto v : blocked_[side]) k += v == 0 ? 1 : 0;
  return blocked_[side].empty() ? 0.0 : static_cast<double>(k) / static_cast<double>(blocked_[side].size());
}

// ------------------------------------------------------------------------------------------- check_all

Violations check_all(const Problem& p, const Placement& pl) {
  Violations v;
  Legality L(p);
  L.reset(pl);
  std::vector<int> nb;
  const Coord reach = std::max({p.clearance, kThroughMargin, kThroughThrough, p.max_need});
  for (std::size_t a = 0; a < p.parts.size(); ++a) {
    const int ia = static_cast<int>(a);
    if (!L.inside_ok(ia, pl.pos[a], pl.rot[a])) {
      if (p.parts[a].movable) {
        ++v.outside;
        v.outside_parts.push_back(ia);
      } else {
        ++v.fixed_outside;
      }
    }
    nb.clear();
    L.neighbours(shift(p.parts[a].geom[pl.rot[a]].body, pl.pos[a]).inflated(reach), nb);
    std::sort(nb.begin(), nb.end());
    for (int b : nb) {
      if (b <= ia) continue;
      if (!L.pair_conflict(ia, pl.pos[a], pl.rot[a], b, pl.pos[z(b)], pl.rot[z(b)])) continue;
      if (p.parts[a].movable || p.parts[z(b)].movable) {
        ++v.overlaps;
        v.pairs.emplace_back(ia, b);
      } else {
        ++v.fixed_overlaps;
      }
    }
  }
  return v;
}

std::vector<std::pair<int, int>> keepable_pairs(const Problem& p, const Placement& pl) {
  Legality L(p);
  std::vector<std::pair<int, int>> out;
  for (auto [a, b] : check_all(p, pl).pairs) {
    const Point pa = pl.pos[z(a)], pb = pl.pos[z(b)];
    const int ra = pl.rot[z(a)], rb = pl.rot[z(b)];
    if (L.courtyards_overlap(a, pa, ra, b, pb, rb) && !L.hard_conflict(a, pa, ra, b, pb, rb)) out.push_back({std::min(a, b), std::max(a, b)});
  }
  std::sort(out.begin(), out.end());
  return out;
}

}  // namespace tmk::place
