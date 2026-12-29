// SPDX-License-Identifier: GPL-3.0-or-later
#include "analysis/escape_proof.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>

#include "drc/copper.hpp"
#include "drc/rule_engine.hpp"
#include "geom/shape.hpp"
#include "index/uniform_grid.hpp"

namespace tmk::analysis {
namespace {

using geom::Point;
using LD = double;  // 53-bit significand (~1e-7 nm precision on a 1 m board), 3-5x faster than x87 long double on x86-64

std::string mm(Coord c) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.3g mm", nm_to_mm(c));
  return buf;
}

// A wall: copper of another net (or a hole, or the edge) and how far a probe's centre must stay from it.
// Wall labels are formatted lazily only for walls that actually enclose a pin (99% of pins escape).
enum class WallKind : std::uint8_t { Item, Hole, Edge };
struct Wall {
  const geom::Shape* shape;
  Coord keep;        // clearance plus the probe's half width (the shape's own radius is added when marking)
  WallKind kind = WallKind::Edge;
  int ref = -1;      // cm.items index (Item) or cm.holes index (Hole)
  bool zone = false;
  Point pos;         // where it is, to list the nearest first
};

// The grid around one pin: a cell is blocked when its centre is closer to a wall than `keep - slack`.
struct Grid {
  Coord x0 = 0, y0 = 0, cell = 0;
  int n = 0;  // n x n cells
  index::FastDivU64 cell_div;
  std::vector<std::int32_t> owner;  // -1 free, else the wall index that blocks the cell
  Point centre(int i, int j) const { return {x0 + static_cast<Coord>(i) * cell + cell / 2, y0 + static_cast<Coord>(j) * cell + cell / 2}; }
  int at(int i, int j) const { return j * n + i; }
};

LD point_seg_dist_sq(Point p, Point a, Point b) {
  const LD dx = LD(b.x - a.x), dy = LD(b.y - a.y);
  const LD l2 = dx * dx + dy * dy;
  if (l2 == 0) {
    const LD ex = LD(p.x - a.x), ey = LD(p.y - a.y);
    return ex * ex + ey * ey;
  }
  const LD t = std::clamp((LD(p.x - a.x) * dx + LD(p.y - a.y) * dy) / l2, LD(0), LD(1));
  const LD ex = LD(p.x - a.x) - t * dx, ey = LD(p.y - a.y) - t * dy;
  return ex * ex + ey * ey;
}

// Marks the cells within `reach` of the shape's copper (its skeleton grown by its radius), and the inside of a closed shape.
void mark(Grid& g, const geom::Shape& s, Coord keep, Coord slack, int id) {
  const LD reach = LD(keep) + LD(s.r) - LD(slack);
  if (reach <= 0 && !s.closed) return;
  const Coord r_ceil = reach > 0 ? static_cast<Coord>(std::ceil(reach)) : Coord{0};
  const Coord gx0 = g.x0, gy0 = g.y0;
  const Coord gx1 = gx0 + static_cast<Coord>(g.n) * g.cell;
  const Coord gy1 = gy0 + static_cast<Coord>(g.n) * g.cell;
  if (s.box.x1 + r_ceil < gx0 || s.box.x0 - r_ceil > gx1 || s.box.y1 + r_ceil < gy0 || s.box.y0 - r_ceil > gy1) return;
  const LD reach2 = reach > 0 ? reach * reach : LD(0);
  auto block = [&](int i, int j) {
    auto& o = g.owner[static_cast<std::size_t>(g.at(i, j))];
    if (o < 0) o = id;
  };
  auto cells = [&](Coord lo, Coord hi, Coord origin, int& a, int& b) {
    if (hi < origin) {
      a = 0;
      b = -1;
      return;
    }
    const std::uint64_t n_lim = static_cast<std::uint64_t>(g.n - 1);
    if (lo <= origin) {
      a = 0;
    } else {
      const std::uint64_t qa = g.cell_div(static_cast<std::uint64_t>(lo - origin));
      a = qa > n_lim ? g.n : static_cast<int>(qa);
    }
    const std::uint64_t qb = g.cell_div(static_cast<std::uint64_t>(hi - origin));
    b = qb >= n_lim ? g.n - 1 : static_cast<int>(qb);
  };
  auto seg = [&](Point a, Point b) {
    if (reach <= 0) return;
    const Coord r = r_ceil;
    const Coord sx0 = std::min(a.x, b.x) - r, sx1 = std::max(a.x, b.x) + r;
    const Coord sy0 = std::min(a.y, b.y) - r, sy1 = std::max(a.y, b.y) + r;
    if (sx1 < gx0 || sx0 > gx1 || sy1 < gy0 || sy0 > gy1) return;
    int i0, i1, j0, j1;
    cells(sx0, sx1, gx0, i0, i1);
    cells(sy0, sy1, gy0, j0, j1);
    if (i0 > i1 || j0 > j1) return;
    std::int32_t* const own = g.owner.data();
    const LD cell_d = LD(g.cell);
    const LD x_base = LD(g.x0) + cell_d * 0.5;
    const LD y_base = LD(g.y0) + cell_d * 0.5;
    const LD dx = LD(b.x - a.x), dy = LD(b.y - a.y);
    const LD l2 = dx * dx + dy * dy;
    const LD ax = LD(a.x), ay = LD(a.y);
    const LD inv_cell = 1.0 / cell_d;
    if (l2 == 0) {
      // Circle fast path: compute exact x-span per row instead of testing every pixel in the bounding square.
      for (int j = j0; j <= j1; ++j) {
        const LD ey = (y_base + LD(j) * cell_d) - ay;
        const LD rem = reach2 - ey * ey;
        if (rem <= 0) continue;
        const LD dx_lim = std::sqrt(rem);
        const int r_i0 = std::max(i0, static_cast<int>(std::ceil((ax - dx_lim - x_base) * inv_cell)));
        const int r_i1 = std::min(i1, static_cast<int>(std::floor((ax + dx_lim - x_base) * inv_cell)));
        std::int32_t* const row = own + j * g.n;
        for (int i = r_i0; i <= r_i1; ++i)
          if (row[i] < 0) row[i] = id;
      }
      return;
    }
    if (a.y == b.y) {
      // Horizontal capsule fast path: exact x-span per row.
      const LD xlo = LD(std::min(a.x, b.x)), xhi = LD(std::max(a.x, b.x));
      for (int j = j0; j <= j1; ++j) {
        const LD ey = (y_base + LD(j) * cell_d) - ay;
        const LD rem = reach2 - ey * ey;
        if (rem <= 0) continue;
        const LD dx_lim = std::sqrt(rem);
        int r_i0 = std::max(i0, static_cast<int>(std::ceil((xlo - dx_lim - x_base) * inv_cell)));
        int r_i1 = std::min(i1, static_cast<int>(std::floor((xhi + dx_lim - x_base) * inv_cell)));
        while (r_i0 <= r_i1) {
          const LD ex = (x_base + LD(r_i0) * cell_d) - xlo;
          if (ex >= 0 || ex * ex < rem) break;
          ++r_i0;
        }
        while (r_i1 >= r_i0) {
          const LD ex = (x_base + LD(r_i1) * cell_d) - xhi;
          if (ex <= 0 || ex * ex < rem) break;
          --r_i1;
        }
        std::int32_t* const row = own + j * g.n;
        for (int i = r_i0; i <= r_i1; ++i)
          if (row[i] < 0) row[i] = id;
      }
      return;
    }
    if (a.x == b.x) {
      // Vertical capsule fast path: exact x-span per row.
      const LD ylo = LD(std::min(a.y, b.y)), yhi = LD(std::max(a.y, b.y));
      for (int j = j0; j <= j1; ++j) {
        const LD py = y_base + LD(j) * cell_d;
        const LD ey = py - std::clamp(py, ylo, yhi);
        const LD rem = reach2 - ey * ey;
        if (rem <= 0) continue;
        const LD dx_lim = std::sqrt(rem);
        int r_i0 = std::max(i0, static_cast<int>(std::ceil((ax - dx_lim - x_base) * inv_cell)));
        int r_i1 = std::min(i1, static_cast<int>(std::floor((ax + dx_lim - x_base) * inv_cell)));
        while (r_i0 <= r_i1) {
          const LD ex = (x_base + LD(r_i0) * cell_d) - ax;
          if (ex * ex < rem) break;
          ++r_i0;
        }
        while (r_i1 >= r_i0) {
          const LD ex = (x_base + LD(r_i1) * cell_d) - ax;
          if (ex * ex < rem) break;
          --r_i1;
        }
        std::int32_t* const row = own + j * g.n;
        for (int i = r_i0; i <= r_i1; ++i)
          if (row[i] < 0) row[i] = id;
      }
      return;
    }
    // General diagonal capsule: narrow x-range to the convex scanline intersection [x_min, x_max],
    // filling strictly interior pixels directly and verifying boundary pixels exactly.
    const LD inv_l2 = 1.0 / l2;
    const LD bx = LD(b.x), by = LD(b.y);
    const LD half_x = reach * std::sqrt(l2) / std::fabs(dy);
    const LD slope = dx / dy;
    for (int j = j0; j <= j1; ++j) {
      const LD y = y_base + LD(j) * cell_d;
      const LD py = y - ay;
      const LD py_dy = py * dy;
      LD xmin = LD(std::max(a.x, b.x)) + reach + cell_d;
      LD xmax = LD(std::min(a.x, b.x)) - reach - cell_d;
      // Endpoint circles.
      const LD rema = reach2 - py * py;
      if (rema > 0) {
        const LD da = std::sqrt(rema);
        xmin = std::min(xmin, ax - da);
        xmax = std::max(xmax, ax + da);
      }
      const LD pyb = y - by;
      const LD remb = reach2 - pyb * pyb;
      if (remb > 0) {
        const LD db = std::sqrt(remb);
        xmin = std::min(xmin, bx - db);
        xmax = std::max(xmax, bx + db);
      }
      // Line strip intersected with the segment's perpendicular slab 0 <= (x-ax)*dx + py*dy <= l2.
      const LD xc = ax + py * slope;
      LD s0 = xc - half_x, s1 = xc + half_x;
      const LD t0 = -py_dy / dx, t1 = (l2 - py_dy) / dx;
      const LD p0 = ax + std::min(t0, t1), p1 = ax + std::max(t0, t1);
      s0 = std::max(s0, p0);
      s1 = std::min(s1, p1);
      if (s0 <= s1) {
        xmin = std::min(xmin, s0);
        xmax = std::max(xmax, s1);
      }
      if (xmin > xmax) continue;
      const int r_i0 = std::max(i0, static_cast<int>(std::floor((xmin - x_base) * inv_cell)));
      const int r_i1 = std::min(i1, static_cast<int>(std::ceil((xmax - x_base) * inv_cell)));
      std::int32_t* const row = own + j * g.n;
      for (int i = r_i0; i <= r_i1; ++i) {
        if (row[i] >= 0) continue;
        if (i > r_i0 + 1 && i < r_i1 - 1) {
          row[i] = id;
          continue;
        }
        const LD px = (x_base + LD(i) * cell_d) - ax;
        const LD t = std::clamp((px * dx + py_dy) * inv_l2, 0.0, 1.0);
        const LD ex = px - t * dx, ey = py - t * dy;
        if (ex * ex + ey * ey < reach2) row[i] = id;
      }
    }
  };
  if (s.pts.size() == 1) {
    seg(s.pts[0], s.pts[0]);
  } else {
    for (std::size_t k = 0; k + 1 < s.pts.size(); ++k) seg(s.pts[k], s.pts[k + 1]);
    if (s.closed && s.pts.size() > 2) seg(s.pts.back(), s.pts.front());
  }
  if (s.closed && s.pts.size() > 2) {  // the inside, row by row (crossings of the row's centre line)
    Coord ylo = s.pts[0].y, yhi = ylo;
    for (const auto& p : s.pts) ylo = std::min(ylo, p.y), yhi = std::max(yhi, p.y);
    int j0, j1;
    cells(ylo, yhi, g.y0, j0, j1);
    if (j0 > j1) return;
    std::vector<LD> xs;
    for (int j = j0; j <= j1; ++j) {
      const LD y = LD(g.centre(0, j).y);
      xs.clear();
      for (std::size_t k = 0; k < s.pts.size(); ++k) {
        const Point a = s.pts[k], b = s.pts[(k + 1) % s.pts.size()];
        if ((LD(a.y) <= y) != (LD(b.y) <= y)) xs.push_back(LD(a.x) + (y - LD(a.y)) * LD(b.x - a.x) / LD(b.y - a.y));
      }
      std::sort(xs.begin(), xs.end());
      for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
        int i0, i1;
        cells(static_cast<Coord>(std::ceil(xs[k])), static_cast<Coord>(std::floor(xs[k + 1])), g.x0 + g.cell / 2, i0, i1);
        for (int i = i0; i <= i1; ++i) block(i, j);
      }
    }
  }
}

}  // namespace

std::string pad_label(const model::Board& board, int pad) {
  if (pad < 0 || static_cast<std::size_t>(pad) >= board.pads.size()) return "?";
  const auto& p = board.pads[static_cast<std::size_t>(pad)];
  const std::string ref = p.footprint >= 0 && static_cast<std::size_t>(p.footprint) < board.footprints.size()
                              ? board.footprints[static_cast<std::size_t>(p.footprint)].reference
                              : std::string("?");
  return ref + "." + p.number;
}

struct EscapeAnalyser::Impl {
  const model::Board& b;
  const model::DesignRules& rules;
  EscapeOptions opt;
  drc::CopperModel cm;
  drc::RuleEngine re;
  std::vector<int> item_of_pad;  // board pad -> copper item with its copper (-1: none)
  std::unique_ptr<index::UniformGrid> item_grid, hole_grid;
  Impl(const model::Board& board, const model::DesignRules& r, EscapeOptions o) : b(board), rules(r), opt(o), cm(drc::build_copper(board)), re(board, r) {
    item_of_pad.assign(b.pads.size(), -1);
    geom::Box all;
    for (std::size_t i = 0; i < cm.items.size(); ++i) {
      const auto& it = cm.items[i];
      if (!it.removed && !it.box.empty()) all.add(it.box);
      if (it.kind == drc::ItemKind::Pad && it.bare_of < 0 && it.index >= 0) item_of_pad[static_cast<std::size_t>(it.index)] = static_cast<int>(i);
    }
    for (const auto& h : cm.holes)
      if (!h.removed) all.add(h.shape.box);
    if (all.empty()) all = geom::Box{0, 0, 1, 1};
    all = all.inflated(1'000'000);
    item_grid = std::make_unique<index::UniformGrid>(all, 1'000'000, cm.items.size());
    for (std::size_t i = 0; i < cm.items.size(); ++i)
      if (!cm.items[i].removed && !cm.items[i].shapes.empty()) item_grid->insert(static_cast<int>(i), cm.items[i].box);
    item_grid->freeze();
    hole_grid = std::make_unique<index::UniformGrid>(all, 1'000'000, cm.holes.size());
    for (std::size_t i = 0; i < cm.holes.size(); ++i)
      if (!cm.holes[i].removed) hole_grid->insert(static_cast<int>(i), cm.holes[i].shape.box);
    hole_grid->freeze();
  }

  std::string wall_label(const Wall& w) const {
    if (w.kind == WallKind::Edge) return "the board edge";
    if (w.kind == WallKind::Hole) {
      const auto& h = cm.holes[static_cast<std::size_t>(w.ref)];
      return h.pad >= 0 ? pad_label(b, h.pad) + "'s hole" : std::string("a hole");
    }
    const auto& it = cm.items[static_cast<std::size_t>(w.ref)];
    const std::string nn = it.net > 0 && static_cast<std::size_t>(it.net) < b.nets.size() ? b.nets[static_cast<std::size_t>(it.net)].name : "no-net";
    switch (it.kind) {
      case drc::ItemKind::Pad: return pad_label(b, it.bare_of >= 0 ? cm.items[static_cast<std::size_t>(it.bare_of)].index : it.index);
      case drc::ItemKind::Zone: return "the " + nn + " zone fill";
      case drc::ItemKind::Via: return "a " + nn + " via";
      case drc::ItemKind::Graphic: return "copper graphics";
      default: return "a " + nn + " track";
    }
  }

  // The walls a probe (a track of `width`, or a via of diameter `width` when `via`) of `net` meets on `layer` near `box`.
  // `soft`: zone fills of other nets are no walls (route --soft-zones), nor net-less copper graphics that touch `pin` (route
  // --soft-copper-graphics gives them the pin's net).
  std::vector<Wall> walls(model::NetId net, int layer, Coord width, bool via, const geom::Box& box, bool soft, const drc::CopperItem* pin,
                          std::vector<int>& ids, Coord drill = 0) const {
    drc::CopperItem probe;
    probe.kind = via ? drc::ItemKind::Via : drc::ItemKind::Track;
    probe.net = net;
    probe.layers = via ? model::LayerMask((model::LayerMask{1} << b.copper_count()) - 1) : model::layer_bit(layer);
    probe.width = width;
    std::vector<Wall> out;
    const Coord reach = width / 2 + re.max_clearance() + 1'000'000;
    const geom::Box near{box.x0 - reach, box.y0 - reach, box.x1 + reach, box.y1 + reach};
    item_grid->query_sorted(near, ids);
    for (const int id : ids) {
      const auto& it = cm.items[static_cast<std::size_t>(id)];
      if (it.removed || it.net == net || !(it.layers & model::layer_bit(layer)) || it.shapes.empty()) continue;
      if (soft && it.kind == drc::ItemKind::Zone) continue;
      if (soft && it.kind == drc::ItemKind::Graphic && it.net == 0 && pin && touches(*pin, it)) continue;
      if (it.box.x1 < near.x0 || it.box.x0 > near.x1 || it.box.y1 < near.y0 || it.box.y0 > near.y1) continue;
      const Coord keep = width / 2 + re.clearance(probe, it, layer);
      const bool soft_wall = it.kind == drc::ItemKind::Zone || (it.kind == drc::ItemKind::Graphic && it.net == 0 && pin && touches(*pin, it));
      for (const auto& s : it.shapes) out.push_back({&s, keep, WallKind::Item, id, soft_wall, it.pos});
    }
    const Coord hole_reach = std::max(reach, drill / 2 + rules.minimums.hole_to_hole + 1'000'000);
    const geom::Box near_hole{box.x0 - hole_reach, box.y0 - hole_reach, box.x1 + hole_reach, box.y1 + hole_reach};
    hole_grid->query_sorted(near_hole, ids);
    for (const int id : ids) {
      const auto& h = cm.holes[static_cast<std::size_t>(id)];
      if (h.removed || (h.net == net && h.net != 0)) continue;
      const drc::CopperItem* owner = h.item >= 0 ? &cm.items[static_cast<std::size_t>(h.item)] : nullptr;
      Coord keep = width / 2 + re.hole_clearance(owner, probe, layer);
      if (via) keep = std::max(keep, drill / 2 + rules.minimums.hole_to_hole);  // the via's own hole against this one
      out.push_back({&h.shape, keep, WallKind::Hole, id, false, h.pos});
    }
    const Coord edge_keep = width / 2 + re.edge_clearance(probe, layer);
    const geom::Box near_edge = box.inflated_nonempty(edge_keep + 1'000'000);
    for (const auto* list : {&cm.edges, &cm.margins})
      for (const auto& e : *list)
        if (e.box.intersects(near_edge))
          out.push_back({&e, edge_keep, WallKind::Edge, -1, false, e.pts.empty() ? Point{} : e.pts[0]});
    return out;
  }

  static bool touches(const drc::CopperItem& a, const drc::CopperItem& b) {
    if (!(a.layers & b.layers) || a.box.x1 < b.box.x0 || b.box.x1 < a.box.x0 || a.box.y1 < b.box.y0 || b.box.y1 < a.box.y0) return false;
    for (const auto& sa : a.shapes)
      for (const auto& sb : b.shapes)
        if (geom::closer_than(sa, sb, 1)) return true;
    return false;
  }

  // The square searched: `opt.window` beyond the pin's copper on every side (a track that gets that far is out).
  void init_grid_around(Grid& g, Point c, const drc::CopperItem& pin) const {
    const Coord cell = std::max<Coord>(opt.cell, 1'000);
    if (g.cell != cell) {
      g.cell = cell;
      g.cell_div = index::FastDivU64(static_cast<std::uint64_t>(cell));
    }
    const Coord half = std::max({c.x - pin.box.x0, pin.box.x1 - c.x, c.y - pin.box.y0, pin.box.y1 - c.y, Coord{0}}) + opt.window;
    g.n = static_cast<int>(2 * half / g.cell) + 1;
    g.x0 = c.x - static_cast<Coord>(g.n / 2) * g.cell - g.cell / 2;
    g.y0 = c.y - static_cast<Coord>(g.n / 2) * g.cell - g.cell / 2;
    const std::size_t sz = static_cast<std::size_t>(g.n) * static_cast<std::size_t>(g.n);
    g.owner.resize(sz);
    std::memset(g.owner.data(), 0xFF, sz * sizeof(std::int32_t));
  }

  geom::Box box_of(const Grid& g) const { return {g.x0, g.y0, g.x0 + static_cast<Coord>(g.n) * g.cell, g.y0 + static_cast<Coord>(g.n) * g.cell}; }

  // Floods the free cells from the pin's copper: reached cells (1), and whether the flood left the window or touched other
  // copper of the net.
  struct Flood {
    std::vector<std::uint8_t> reached;
    bool out = false;
  };
  void flood(const Grid& g, const drc::CopperItem& pin, const Grid& goal, Coord half_width, Flood& f, std::vector<int>& q) const {
    f.reached.assign(g.owner.size(), 0);
    f.out = false;
    q.clear();
    const Coord slack = g.cell * 7072 / 10000;
    const Coord pad_grow = half_width + slack + g.cell;
    const int i0 = std::max(0, static_cast<int>(std::floor(LD(pin.box.x0 - pad_grow - g.x0) / LD(g.cell))));
    const int i1 = std::min(g.n - 1, static_cast<int>(std::floor(LD(pin.box.x1 + pad_grow - g.x0) / LD(g.cell))));
    const int j0 = std::max(0, static_cast<int>(std::floor(LD(pin.box.y0 - pad_grow - g.y0) / LD(g.cell))));
    const int j1 = std::min(g.n - 1, static_cast<int>(std::floor(LD(pin.box.y1 + pad_grow - g.y0) / LD(g.cell))));
    // Precompute per-shape constants outside the pixel loop (hot on rotated/oval/custom pads).
    struct SeedShape {
      const geom::Shape* s;
      LD lim, lim2;
      LD rx0, ry0, rx1, ry1;
      LD ax, ay, dx, dy, inv_l2;
      Coord bx0, by0, bx1, by1;
      int kind;  // 0 = axis_rect, 1 = disk, 2 = capsule (2 pts), 3 = general
    };
    SeedShape ss_stack[8];
    std::vector<SeedShape> ss_heap;
    SeedShape* ss = pin.shapes.size() <= 8 ? ss_stack : (ss_heap.resize(pin.shapes.size()), ss_heap.data());
    const std::size_t nss = pin.shapes.size();
    for (std::size_t si = 0; si < nss; ++si) {
      const auto& s = pin.shapes[si];
      SeedShape& d = ss[si];
      d.s = &s;
      d.lim = LD(s.r) + LD(half_width) + LD(slack);
      d.lim2 = d.lim * d.lim;
      const Coord grow = static_cast<Coord>(std::ceil(d.lim)) + 1;
      d.bx0 = s.box.x0 - grow;
      d.by0 = s.box.y0 - grow;
      d.bx1 = s.box.x1 + grow;
      d.by1 = s.box.y1 + grow;
      if (s.axis_rect) {
        d.kind = 0;
        d.rx0 = LD(s.box.x0 + s.r);
        d.ry0 = LD(s.box.y0 + s.r);
        d.rx1 = LD(s.box.x1 - s.r);
        d.ry1 = LD(s.box.y1 - s.r);
      } else if (s.pts.size() == 1) {
        d.kind = 1;
        d.ax = LD(s.pts[0].x);
        d.ay = LD(s.pts[0].y);
      } else if (!s.closed && s.pts.size() == 2) {
        d.ax = LD(s.pts[0].x);
        d.ay = LD(s.pts[0].y);
        d.dx = LD(s.pts[1].x - s.pts[0].x);
        d.dy = LD(s.pts[1].y - s.pts[0].y);
        const LD l2 = d.dx * d.dx + d.dy * d.dy;
        if (l2 == 0) {
          d.kind = 1;
        } else {
          d.kind = 2;
          d.inv_l2 = 1.0 / l2;
        }
      } else {
        d.kind = 3;
      }
    }
    const std::int32_t* const own0 = g.owner.data();
    const Coord cell_c = g.cell, x0_c = g.x0 + g.cell / 2, y0_c = g.y0 + g.cell / 2;
    for (int j = j0; j <= j1; ++j) {
      const Coord cy = y0_c + static_cast<Coord>(j) * cell_c;
      const LD cy_d = LD(cy);
      const int row_base = j * g.n;
      for (int i = i0; i <= i1; ++i) {
        const int k = row_base + i;
        if (own0[k] >= 0) continue;
        const Coord cx = x0_c + static_cast<Coord>(i) * cell_c;
        const LD cx_d = LD(cx);
        bool in = false;
        for (std::size_t si = 0; si < nss; ++si) {
          const SeedShape& d = ss[si];
          if (cx < d.bx0 || cx > d.bx1 || cy < d.by0 || cy > d.by1) continue;
          if (d.kind == 0) {
            const LD dx = cx_d < d.rx0 ? (d.rx0 - cx_d) : (cx_d > d.rx1 ? (cx_d - d.rx1) : 0.0);
            const LD dy = cy_d < d.ry0 ? (d.ry0 - cy_d) : (cy_d > d.ry1 ? (cy_d - d.ry1) : 0.0);
            if (dx * dx + dy * dy <= d.lim2) {
              in = true;
              break;
            }
          } else if (d.kind == 1) {
            const LD ex = cx_d - d.ax, ey = cy_d - d.ay;
            if (ex * ex + ey * ey <= d.lim2) {
              in = true;
              break;
            }
          } else if (d.kind == 2) {
            const LD px = cx_d - d.ax, py = cy_d - d.ay;
            const LD t = std::clamp((px * d.dx + py * d.dy) * d.inv_l2, 0.0, 1.0);
            const LD ex = px - t * d.dx, ey = py - t * d.dy;
            if (ex * ex + ey * ey <= d.lim2) {
              in = true;
              break;
            }
          } else {
            const auto& s = *d.s;
            const Point c{cx, cy};
            if (s.closed && s.pts.size() > 2 && geom::point_in_polygon(c, s.pts)) {
              in = true;
              break;
            }
            for (std::size_t m = 0; m + 1 < s.pts.size(); ++m)
              if (point_seg_dist_sq(c, s.pts[m], s.pts[m + 1]) <= d.lim2) {
                in = true;
                break;
              }
            if (!in && s.closed && s.pts.size() > 2 && point_seg_dist_sq(c, s.pts.back(), s.pts.front()) <= d.lim2) in = true;
            if (in) break;
          }
        }
        if (in) {
          f.reached[static_cast<std::size_t>(k)] = 1;
          q.push_back(k);
        }
      }
    }
    const int n = g.n;
    const std::int32_t* const own = g.owner.data();
    const std::int32_t* const g_own = goal.owner.data();
    std::uint8_t* const rch = f.reached.data();
    // Check seeded pad cells against goal/border immediately, then run LIFO DFS: escaping pins walk
    // straight out to the window boundary in O(R) instead of filling O(R^2) BFS circles, while enclosed
    // pins still visit the exact same connected component in `f.reached`.
    for (const int k : q) {
      if (g_own[k] >= 0) {
        f.out = true;
        return;
      }
    }
    while (!q.empty()) {
      const int k = q.back();
      q.pop_back();
      const int r0 = k - n, r2 = k + n;
      const int nbrs[8] = {r0 - 1, r0 + 1, r2 - 1, r2 + 1, r0, r2, k - 1, k + 1};
      for (const int m : nbrs) {
        if (rch[m] || own[m] >= 0) continue;
        if (g_own[m] >= 0) {
          f.out = true;
          return;
        }
        rch[m] = 1;
        q.push_back(m);
      }
    }
  }

  PinEscape analyse(int pad, bool soft) const;
};

EscapeAnalyser::EscapeAnalyser(const model::Board& board, const model::DesignRules& rules, EscapeOptions opt) : impl_(new Impl(board, rules, opt)) {}
EscapeAnalyser::~EscapeAnalyser() { delete impl_; }

PinEscape EscapeAnalyser::Impl::analyse(int pad, bool soft) const {
  const Impl& m = *this;
  PinEscape r;
  r.pad = pad;
  if (pad < 0 || static_cast<std::size_t>(pad) >= m.b.pads.size()) return r;
  const int item_i = m.item_of_pad[static_cast<std::size_t>(pad)];
  const auto& P = m.b.pads[static_cast<std::size_t>(pad)];
  if (item_i < 0 || P.net <= 0) return r;
  const auto& pin = m.cm.items[static_cast<std::size_t>(item_i)];
  const std::string net_name = static_cast<std::size_t>(P.net) < m.b.nets.size() ? m.b.nets[static_cast<std::size_t>(P.net)].name : std::string();
  const auto& nc = m.rules.class_for(net_name);
  r.analysed = true;
  r.width = nc.track_width;
  const Coord slack = std::max<Coord>(m.opt.cell, 1'000) * 7072 / 10000;
  const int nl = m.b.copper_count();

  // Reusable per-analyse buffers to avoid repeated allocations across layers and binary-search steps.
  Grid goal_buf, work_g, via_ok_buf;
  Impl::Flood work_f;
  std::vector<int> flood_q, query_ids;
  // Goal cells: other copper of the net (reaching it, the net goes on from there).
  auto fill_goal_grid = [&](const Grid& like, int layer, Coord half_width) {
    goal_buf.x0 = like.x0;
    goal_buf.y0 = like.y0;
    goal_buf.cell = like.cell;
    goal_buf.cell_div = like.cell_div;
    goal_buf.n = like.n;
    const std::size_t sz = like.owner.size();
    goal_buf.owner.resize(sz);
    std::memset(goal_buf.owner.data(), 0xFF, sz * sizeof(std::int32_t));
    // Mark all 4 border edges as goal cells so flood() exits on any border cell without k / n division.
    if (goal_buf.n > 0) {
      const int gn = goal_buf.n;
      for (int i = 0; i < gn; ++i) {
        goal_buf.owner[static_cast<std::size_t>(i)] = 0;
        goal_buf.owner[static_cast<std::size_t>((gn - 1) * gn + i)] = 0;
      }
      for (int j = 1; j + 1 < gn; ++j) {
        goal_buf.owner[static_cast<std::size_t>(j * gn)] = 0;
        goal_buf.owner[static_cast<std::size_t>(j * gn + gn - 1)] = 0;
      }
    }
    const geom::Box gb = m.box_of(goal_buf).inflated(half_width + slack + goal_buf.cell);
    m.item_grid->query_sorted(gb, query_ids);
    for (const int id : query_ids) {
      const auto& it = m.cm.items[static_cast<std::size_t>(id)];
      if (it.removed || it.net != P.net || &it == &pin || !(it.layers & model::layer_bit(layer))) continue;
      if (it.kind == drc::ItemKind::Pad && it.index >= 0 && m.b.pads[static_cast<std::size_t>(it.index)].footprint == P.footprint &&
          m.b.pads[static_cast<std::size_t>(it.index)].number == P.number)
        continue;  // the same pin's other copper (a padstack split): not another connection point
      for (const auto& s : it.shapes) mark(goal_buf, s, half_width, -slack, 0);  // touching it connects
    }
  };

  // Does a track of `width` get out of the pin on `layer`? (reached cells kept for the via test)
  auto try_layer = [&](int layer, Coord width, Grid& g, Impl::Flood& f) {
    m.init_grid_around(g, P.pos, pin);
    const auto ws = m.walls(P.net, layer, width, false, m.box_of(g), soft, &pin, query_ids);
    for (std::size_t w = 0; w < ws.size(); ++w) mark(g, *ws[w].shape, ws[w].keep, slack, static_cast<int>(w));
    fill_goal_grid(g, layer, width / 2);
    m.flood(g, pin, goal_buf, width / 2, f, flood_q);
    return std::make_pair(f.out, ws);
  };

  r.clearance = nc.clearance;  // reported; each wall carries the clearance the rules give for it

  // Is the pin walled in for tracks of width `w` and vias of diameter `via_d` (hole `drill`)? A via counts when it fits in the space
  // the track reaches (in the pin's own pad only with --via-in-pad).
  struct Walled {
    bool any_layer = false, out = false, via = false, via_in_pad = false;
    int out_layer = -1;
    std::vector<int> layers;
    std::map<std::string, std::pair<LD, bool>> walls;  // what -> (distance from the pin, a soft wall)
  };
  auto walled = [&](Coord w, Coord via_d, Coord drill, bool want_walls) {
    Walled res;
    bool via_grid_built = false;
    for (int L = 0; L < nl; ++L) {
      if (!(pin.layers & model::layer_bit(L))) continue;
      res.any_layer = true;
      const auto [out, ws] = try_layer(L, w, work_g, work_f);
      if (out) {
        res.out = true;
        res.out_layer = L;
        return res;
      }
      res.layers.push_back(L);
      if (want_walls) {  // what blocks the cells next to the reached space
        std::vector<std::uint8_t> seen_wall(ws.size(), 0);
        for (int j = 1; j + 1 < work_g.n; ++j)
          for (int i = 1; i + 1 < work_g.n; ++i) {
            if (!work_f.reached[static_cast<std::size_t>(work_g.at(i, j))]) continue;
            for (const int k : {work_g.at(i + 1, j), work_g.at(i - 1, j), work_g.at(i, j + 1), work_g.at(i, j - 1)}) {
              const int o = work_g.owner[static_cast<std::size_t>(k)];
              if (o < 0 || seen_wall[static_cast<std::size_t>(o)]) continue;
              seen_wall[static_cast<std::size_t>(o)] = 1;
              const Wall& wl = ws[static_cast<std::size_t>(o)];
              const LD d = std::hypot(LD(wl.pos.x - P.pos.x), LD(wl.pos.y - P.pos.y));
              const std::string what = m.wall_label(wl);
              auto it = res.walls.find(what);
              if (it == res.walls.end() || d < it->second.first) res.walls[what] = {d, wl.zone};
            }
          }
      }
      if (!via_grid_built) {  // cells where the via keeps its clearances on every copper layer
        m.init_grid_around(via_ok_buf, P.pos, pin);
        for (int V = 0; V < nl; ++V) {
          const auto vs = m.walls(P.net, V, via_d, true, m.box_of(via_ok_buf), soft, &pin, query_ids, drill);
          for (std::size_t v = 0; v < vs.size(); ++v) mark(via_ok_buf, *vs[v].shape, vs[v].keep, slack, static_cast<int>(v));
        }
        via_grid_built = true;
      }
      for (int j = 0; j < work_g.n && !res.via; ++j)
        for (int i = 0; i < work_g.n; ++i) {
          const int k = work_g.at(i, j);
          if (!work_f.reached[static_cast<std::size_t>(k)] || via_ok_buf.owner[static_cast<std::size_t>(k)] >= 0) continue;
          const Point c = work_g.centre(i, j);
          bool in_pad = false;
          for (const auto& sh : pin.shapes)
            if (sh.closed && sh.pts.size() > 2 && geom::point_in_polygon(c, sh.pts)) in_pad = true;
          if (in_pad && !m.opt.via_in_pad) {
            res.via_in_pad = true;
            continue;
          }
          res.via = true;
          break;
        }
      if (res.via) return res;
    }
    return res;
  };

  const std::string who = pad_label(m.b, pad) + " (" + net_name + ")";
  const Walled at_class = walled(nc.track_width, nc.via_diameter, nc.via_drill, true);
  if (!at_class.any_layer) {
    r.analysed = false;
    return r;
  }
  if (at_class.out || at_class.via) {
    r.text = who + " can get out past the board's fixed copper" +
             (at_class.out ? " on " + m.b.copper_name(at_class.out_layer) : std::string(" through a via")) +
             ": what keeps it open is the routed copper of other nets (congestion), not the placement.";
    return r;
  }
  r.layers_enclosed = at_class.layers;
  std::vector<std::pair<LD, std::string>> walls;
  for (const auto& [what, d] : at_class.walls) {
    walls.push_back({d.first, what});
    r.soft_wall |= d.second;
  }
  std::sort(walls.begin(), walls.end());
  for (std::size_t k = 0; k < walls.size() && k < 6; ++k) r.walls.push_back(walls[k].second);

  // A class's track width and via size are defaults, not limits: the proof holds only for the board's minimum track and via
  // (KiCad's DRC checks those; 10 um when the board sets none).
  const Coord min_w = std::min(nc.track_width, std::max<Coord>(m.rules.minimums.track_width, 10'000));
  const Coord min_drill = std::min(nc.via_drill, std::max<Coord>(m.rules.minimums.through_hole_diameter, 10'000));
  const Coord min_via = std::min(nc.via_diameter, std::max({m.rules.minimums.via_diameter, min_drill + 2 * m.rules.minimums.via_annular_width, min_drill}));
  const Walled at_min = min_w < nc.track_width || min_via < nc.via_diameter ? walled(min_w, min_via, min_drill, false) : at_class;
  std::string layers;
  for (const int L : r.layers_enclosed) layers += (layers.empty() ? "" : ", ") + m.b.copper_name(L);
  std::string wall_names;
  for (const auto& w : r.walls) wall_names += (wall_names.empty() ? "" : ", ") + w;
  if (at_min.out || at_min.via) {
    if (at_min.out) {  // the widest track that gets out: lo gets out, hi does not
      Coord lo = min_w, hi = nc.track_width;
      while (hi - lo > 5'000) {
        const Coord mid = (lo + hi) / 2;
        (walled(mid, nc.via_diameter, nc.via_drill, false).out ? lo : hi) = mid;
      }
      r.neck_width = lo;
    }
    r.small_via_fits = !at_min.out;
    r.text = who + " is walled in on " + layers + " for its class's " + mm(nc.track_width) + " track and " + mm(nc.via_diameter) + " via" +
             (wall_names.empty() ? "" : " (" + wall_names + ")") + ", but " +
             (at_min.out ? "a track of " + mm(r.neck_width) + " gets out (a neck-down)." : "a via of " + mm(min_via) + " fits beside it.");
    return r;
  }
  r.enclosed = true;
  r.via_in_pad_fits = at_min.via_in_pad;
  r.text = who + " cannot be connected as placed: on " + layers + " the fixed copper" + (wall_names.empty() ? "" : " (" + wall_names + ")") +
           " leaves no way out even for a track of the board's minimum width (" + mm(min_w) + ") with its clearances, and no via fits beside it.";
  if (r.via_in_pad_fits) r.text += " A via in the pad would fit (--via-in-pad).";
  else r.text += " Moving a part or changing the rules is needed.";
  return r;
}

PinEscape EscapeAnalyser::run(int pad) const {
  PinEscape r = impl_->analyse(pad, impl_->opt.soft);
  if (!r.enclosed || impl_->opt.soft) return r;
  // Walled in with zone fills, or net-less copper graphics on the pin, among the walls: the router's view, not the placement's.
  // Ask again without them.
  const PinEscape bare = impl_->analyse(pad, true);
  if (bare.enclosed) return r;
  const auto& pin = impl_->cm.items[static_cast<std::size_t>(impl_->item_of_pad[static_cast<std::size_t>(pad)])];
  bool zones = false, graphics = false;
  for (const auto& w : r.walls) zones |= w.find("zone fill") != std::string::npos;
  for (const auto& it : impl_->cm.items) graphics |= it.kind == drc::ItemKind::Graphic && it.net == 0 && Impl::touches(pin, it);
  zones |= !graphics;
  r.enclosed = false;
  r.soft_only = true;
  r.neck_width = 0;
  r.via_in_pad_fits = false;
  r.text = pad_label(impl_->b, pad) + " is walled in only by " +
           (zones && graphics ? std::string("zone fills and net-less copper graphics on the pin")
            : zones           ? std::string("zone fills of other nets")
                              : std::string("net-less copper graphics that cover the pin (a designer's pour)")) +
           ":" + (zones ? " --soft-zones routes through fills and refills the zones afterwards;" : "") +
           (graphics ? " --soft-copper-graphics gives such graphics the net of the pads they touch;" : "");
  r.text.back() = '.';
  return r;
}

}  // namespace tmk::analysis
