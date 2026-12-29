// SPDX-License-Identifier: GPL-3.0-or-later
#include "route/obstacles.hpp"

#include "drc/coupling.hpp"

#include <array>
#include <optional>
#include <tuple>
#include <algorithm>
#include <bit>
#include <cmath>
#include <memory>

namespace tmk::route {

using geom::Point;
using geom::Shape;

struct FixedBoardData {
  struct LoopBands {
    std::vector<std::uint32_t> start;
    std::vector<std::uint32_t> edges;
  };
  struct Aperture {
    std::vector<geom::Shape> shapes;
    Coord margin = 0;
    model::NetId net = 0;
    geom::Box box;
    bool pad = false;
    bool bridged = false;
  };
  struct Keepout {
    geom::Shape area;
    model::LayerMask copper = 0;
    bool tracks = false;
    bool vias = false;
  };

  drc::CopperModel cm;
  std::unique_ptr<drc::ZoneFills> fills;
  std::vector<std::unique_ptr<index::UniformGrid>> fgrid;
  std::unique_ptr<index::UniformGrid> fgrid_all;
  std::unique_ptr<index::UniformGrid> fhgrid;
  std::vector<int> item_hole;
  std::unique_ptr<index::UniformGrid> egrid;
  std::vector<geom::Shape> edge_segs;
  geom::Box bounds;
  std::vector<geom::Point> outline;
  std::vector<std::vector<geom::Point>> cutouts;
  std::vector<std::uint8_t> inside_raster;
  int ir_w = 0, ir_h = 0;
  std::vector<LoopBands> loop_bands;
  std::vector<Keepout> keepouts;
  geom::Box keepouts_box;
  std::vector<geom::Shape> mask_open[2];
  std::vector<geom::Box> mask_open_box100k[2];
  geom::Box mask_open_union[2];
  std::vector<Aperture> apertures[2];
  std::unique_ptr<index::UniformGrid> agrid[2];
  std::vector<std::pair<int, geom::Shape>> texts;
  std::vector<std::vector<geom::Shape>> texts_by_layer;
  std::vector<geom::Box> texts_box;
  Coord via_mask = 0;
};

const drc::ZoneFills& Obstacles::zone_fills() const { return *fx_->fills; }
const geom::PolygonIndex* Obstacles::zone_fill_index(int item) const {
  if (!fx_->fills || item < 0 || static_cast<std::size_t>(item) >= fx_->fills->slot.size()) return nullptr;
  const int s = fx_->fills->slot[static_cast<std::size_t>(item)];
  return s >= 0 ? &fx_->fills->index[static_cast<std::size_t>(s)] : nullptr;
}
const std::vector<std::pair<int, geom::Shape>>& Obstacles::copper_texts() const { return fx_->texts; }
const index::UniformGrid& Obstacles::fixed_grid_all() const { return *fx_->fgrid_all; }
geom::Box Obstacles::bounds() const { return fx_->bounds; }
const std::vector<geom::Point>& Obstacles::outline() const { return fx_->outline; }

template <class F>
void Obstacles::aperture_codes(const geom::Shape& s, int layer, bool via_probe, F&& hit) const {
  const int side = layer == 0 ? 0 : layer == b_.copper_count() - 1 ? 1 : -1;
  if (side >= 0 && !fx_->apertures[side].empty()) {
    const Coord extra = 1'000 + (via_probe ? via_mask_ : 0);
    const geom::Box qbox = s.box.inflated_nonempty(extra + 1);
    bool stop = false;
    fx_->agrid[side]->query_until_frozen(qbox, [&](int id) {
      const auto& a = fx_->apertures[side][static_cast<std::size_t>(id)];
      if (a.bridged && soft_bridged_masks_) return false;
      if (a.pad && soft_pad_masks_) return false;
      if (!a.box.intersects(qbox)) return false;
      for (const auto& u : a.shapes)
        if (geom::closer_than(s, u, a.margin + extra)) {
          stop = hit(a.net);
          return stop;
        }
      return false;
    });
    if (stop) return;
  }
  if (layer >= 0 && static_cast<std::size_t>(layer) < fx_->texts_by_layer.size() && !fx_->texts_by_layer[static_cast<std::size_t>(layer)].empty()) {
    const Coord tc = std::max(r_.minimums.clearance, r_.default_class().clearance);
    if (fx_->texts_box[static_cast<std::size_t>(layer)].inflated_nonempty(tc).intersects(s.box)) {
      for (const auto& t : fx_->texts_by_layer[static_cast<std::size_t>(layer)])
        if (t.box.inflated_nonempty(tc).intersects(s.box) && geom::closer_than(s, t, tc))
          if (hit(0)) return;
    }
  }
}

std::shared_ptr<const FixedBoardData> Obstacles::build_fixed(const model::Board& b, bool infer_graphic_nets) {
  auto fx = std::make_shared<FixedBoardData>();
  fx->cm = drc::build_copper(b);
  // KiCad checks routed copper against footprint copper graphics as net-less copper (keyboard-switch
  // footprints, logos), whatever pad they touch: block them for every net.
  for (auto& it : fx->cm.items)
    if (it.kind == drc::ItemKind::Graphic && !(infer_graphic_nets && it.footprint < 0)) it.net = 0;
  fx->fills = std::make_unique<drc::ZoneFills>(fx->cm);
  fx->bounds = b.edge_bbox();
  for (const auto& it : fx->cm.items) fx->bounds.add(it.box);
  if (fx->bounds.empty()) fx->bounds = geom::Box{0, 0, 100'000'000, 100'000'000};
  fx->bounds = fx->bounds.inflated(5'000'000);
  const Coord cell = 1'048'576;  // 2^20 nm (~1.05 mm): power-of-two cell size turns UniformGrid::range into shifts
  const int nl_init = b.copper_count();
  fx->fgrid.resize(static_cast<std::size_t>(nl_init));
  for (int l = 0; l < nl_init; ++l) fx->fgrid[static_cast<std::size_t>(l)] = std::make_unique<index::UniformGrid>(fx->bounds, cell, fx->cm.items.size() + 16, true);
  fx->fgrid_all = std::make_unique<index::UniformGrid>(fx->bounds, cell, fx->cm.items.size() + 16, true);
  for (std::size_t i = 0; i < fx->cm.items.size(); ++i) {
    if (fx->cm.items[i].owner < 0) {
      fx->fgrid_all->insert(static_cast<int>(i), fx->cm.items[i].box);
      for (int l = 0; l < nl_init; ++l)
        if (fx->cm.items[i].layers & model::layer_bit(l)) fx->fgrid[static_cast<std::size_t>(l)]->insert(static_cast<int>(i), fx->cm.items[i].box);
    }
  }
  fx->fgrid_all->freeze();
  for (int l = 0; l < nl_init; ++l) fx->fgrid[static_cast<std::size_t>(l)]->freeze();
  fx->fhgrid = std::make_unique<index::UniformGrid>(fx->bounds, cell, fx->cm.holes.size() + 16, true);
  fx->item_hole.assign(fx->cm.items.size(), -1);
  for (std::size_t i = 0; i < fx->cm.holes.size(); ++i) {
    if (fx->cm.holes[i].item < 0 || fx->cm.items[static_cast<std::size_t>(fx->cm.holes[i].item)].owner < 0)
      fx->fhgrid->insert(static_cast<int>(i), fx->cm.holes[i].shape.box);
    if (fx->cm.holes[i].item >= 0 && static_cast<std::size_t>(fx->cm.holes[i].item) < fx->item_hole.size())
      fx->item_hole[static_cast<std::size_t>(fx->cm.holes[i].item)] = static_cast<int>(i);
  }
  fx->fhgrid->freeze();
  // Board edge as individual segments in a grid, so edge tests cost O(nearby segments).
  for (const auto* list : {&fx->cm.edges, &fx->cm.margins})  // Margin graphics keep copper away like the edge (KiCad)
    for (const auto& e : *list)
      for (std::size_t k = 0; k + 1 < e.pts.size(); ++k) fx->edge_segs.push_back(Shape::segment(e.pts[k], e.pts[k + 1], e.r));
  fx->egrid = std::make_unique<index::UniformGrid>(fx->bounds, cell, fx->edge_segs.size() + 16, true);
  for (std::size_t i = 0; i < fx->edge_segs.size(); ++i) fx->egrid->insert(static_cast<int>(i), fx->edge_segs[i].box);
  fx->egrid->freeze();
  // Board outline: chain all Edge.Cuts pieces into closed loops; the loop with the largest area is the
  // outline, the others are cut-outs. If any pad centre falls outside, the outline is not trusted (edge
  // clearance still applies through the edge segments).
  {
    std::vector<std::vector<Point>> loops = drc::edge_loops(fx->cm.edges);
    auto area = [](const std::vector<Point>& l) {
      long double a = 0;
      for (std::size_t i = 0, j = l.size() - 1; i < l.size(); j = i++)
        a += static_cast<long double>(l[j].x) * static_cast<long double>(l[i].y) - static_cast<long double>(l[i].x) * static_cast<long double>(l[j].y);
      return std::fabs(a) / 2;
    };
    std::size_t best = loops.size();
    for (std::size_t i = 0; i < loops.size(); ++i)
      if (best == loops.size() || area(loops[i]) > area(loops[best])) best = i;
    if (best < loops.size()) {
      fx->outline = loops[best];
      for (std::size_t i = 0; i < loops.size(); ++i)
        if (i != best) fx->cutouts.push_back(loops[i]);
      for (const auto& p : b.pads)
        if (!geom::point_in_polygon(p.pos, fx->outline)) {
          fx->outline.clear();
          fx->cutouts.clear();
          break;
        }
    }
  }
  const Coord gexp = std::max<Coord>(0, b.pad_to_mask_clearance);
  for (int side = 0; side < 2; ++side) {
    const char* ln = side == 0 ? "F.Mask" : "B.Mask";
    std::vector<std::vector<Point>> pieces;
    for (const auto& g : b.graphics)
      if (g.layer == ln && g.kind == model::Graphic::Kind::Line) pieces.push_back({g.a, g.b});
      else if (g.layer == ln && g.kind == model::Graphic::Kind::Arc) pieces.push_back(geom::arc_points(g.a, g.c, g.b, 5'000));
    auto near = [](Point a, Point c) { return std::llabs(a.x - c.x) < 2000 && std::llabs(a.y - c.y) < 2000; };
    std::vector<std::uint8_t> used(pieces.size(), 0);
    for (std::size_t s0 = 0; s0 < pieces.size(); ++s0) {
      if (used[s0]) continue;
      used[s0] = 1;
      std::vector<Point> chain = pieces[s0];
      for (bool grown = true; grown && !near(chain.front(), chain.back());) {
        grown = false;
        for (std::size_t k = 0; k < pieces.size(); ++k) {
          if (used[k]) continue;
          if (near(chain.back(), pieces[k].front())) chain.insert(chain.end(), pieces[k].begin() + 1, pieces[k].end());
          else if (near(chain.back(), pieces[k].back())) chain.insert(chain.end(), pieces[k].rbegin() + 1, pieces[k].rend());
          else continue;
          used[k] = 1;
          grown = true;
          break;
        }
      }
      if (chain.size() >= 4 && near(chain.front(), chain.back())) fx->mask_open[side].push_back(Shape::polygon(chain, gexp));
    }
  }
  std::vector<std::tuple<int, Shape, model::NetId>> fp_openings;
  for (const auto& g : b.graphics) {
    const int side = g.layer == "F.Mask" ? 0 : g.layer == "B.Mask" ? 1 : -1;
    if (side < 0) continue;
    std::optional<Shape> sh;
    if ((g.kind == model::Graphic::Kind::Poly || g.kind == model::Graphic::Kind::Rect) && g.pts.size() >= 3 && (g.filled || g.kind == model::Graphic::Kind::Poly))
      sh = Shape::polygon(g.pts, g.width / 2 + gexp);
    else if (g.kind == model::Graphic::Kind::Circle && g.filled)
      sh = Shape::point(g.a, geom::kiround(std::hypot(static_cast<double>(g.b.x - g.a.x), static_cast<double>(g.b.y - g.a.y))) + g.width / 2 + gexp);
    else if (g.kind == model::Graphic::Kind::Line)
      sh = Shape::segment(g.a, g.b, g.width / 2 + gexp);
    if (!sh) continue;
    model::NetId net = 0;
    int nets = 0;
    if (g.footprint >= 0)
      for (int pi : b.footprints[static_cast<std::size_t>(g.footprint)].pads) {
        const auto& pad = b.pads[static_cast<std::size_t>(pi)];
        bool touches = false;
        for (const auto& ps : drc::pad_shapes(pad))
          if (geom::closer_than(*sh, ps, 1)) touches = true;
        if (!touches) continue;
        if (nets == 0 || pad.net != net) ++nets;
        net = pad.net;
      }
    if (nets == 1 && net != 0) fp_openings.emplace_back(side, *sh, net);
    else fx->mask_open[side].push_back(*sh);
  }
  // Inside-board raster (exact point-in-polygon only in cells the outline or a cut-out crosses).
  if (!fx->outline.empty()) {
    fx->ir_w = static_cast<int>((fx->bounds.x1 - fx->bounds.x0) / ir_cell_) + 1;
    fx->ir_h = static_cast<int>((fx->bounds.y1 - fx->bounds.y0) / ir_cell_) + 1;
    fx->inside_raster.assign(static_cast<std::size_t>(fx->ir_w) * static_cast<std::size_t>(fx->ir_h), 255);
    auto mark_loop = [&](const std::vector<Point>& loop) {
      for (std::size_t i = 0, j = loop.size() - 1; i < loop.size(); j = i++) {
        const Point a = loop[j], c = loop[i];
        const Coord len = std::max(std::llabs(c.x - a.x), std::llabs(c.y - a.y));
        const int n = static_cast<int>(len / (ir_cell_ / 4)) + 1;
        for (int k = 0; k <= n; ++k) {
          const Point q{a.x + (c.x - a.x) * k / n, a.y + (c.y - a.y) * k / n};
          const Coord cx = (q.x - fx->bounds.x0) / ir_cell_, cy = (q.y - fx->bounds.y0) / ir_cell_;
          for (Coord dy = -1; dy <= 1; ++dy)
            for (Coord dx = -1; dx <= 1; ++dx) {
              const Coord x = cx + dx, y = cy + dy;
              if (x >= 0 && y >= 0 && x < fx->ir_w && y < fx->ir_h)
                fx->inside_raster[static_cast<std::size_t>(y) * static_cast<std::size_t>(fx->ir_w) + static_cast<std::size_t>(x)] = 2;
            }
        }
      }
    };
    mark_loop(fx->outline);
    for (const auto& c : fx->cutouts) mark_loop(c);
    auto band_loop = [&](const std::vector<Point>& loop) {
      FixedBoardData::LoopBands lb;
      std::vector<std::vector<std::uint32_t>> rows(static_cast<std::size_t>(fx->ir_h));
      auto row_of = [&](Coord y) {
        const Coord off = y - fx->bounds.y0;
        return off >= 0 ? off / ir_cell_ : -((-off + ir_cell_ - 1) / ir_cell_);
      };
      for (std::size_t i = 0; i < loop.size(); ++i) {
        const Point a = loop[i == 0 ? loop.size() - 1 : i - 1], c = loop[i];
        const Coord r0 = std::max<Coord>(0, row_of(std::min(a.y, c.y))), r1 = std::min<Coord>(fx->ir_h - 1, row_of(std::max(a.y, c.y)));
        for (Coord r = r0; r <= r1; ++r) rows[static_cast<std::size_t>(r)].push_back(static_cast<std::uint32_t>(i));
      }
      lb.start.reserve(rows.size() + 1);
      lb.start.push_back(0);
      for (const auto& r : rows) {
        lb.edges.insert(lb.edges.end(), r.begin(), r.end());
        lb.start.push_back(static_cast<std::uint32_t>(lb.edges.size()));
      }
      fx->loop_bands.push_back(std::move(lb));
    };
    band_loop(fx->outline);
    for (const auto& c : fx->cutouts) band_loop(c);
    std::vector<const std::vector<Point>*> loops{&fx->outline};
    for (const auto& c : fx->cutouts) loops.push_back(&c);
    std::vector<double> xs;
    const double cell_d = static_cast<double>(ir_cell_);
    const double x_base = static_cast<double>(fx->bounds.x0) + cell_d * 0.5;
    const double inv_cell = 1.0 / cell_d;
    for (int y = 0; y < fx->ir_h; ++y) {
      const double yc = static_cast<double>(fx->bounds.y0 + static_cast<Coord>(y) * ir_cell_ + ir_cell_ / 2);
      std::uint8_t* const rrow = fx->inside_raster.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(fx->ir_w);
      auto scan_loop = [&](std::size_t li) {
        xs.clear();
        const auto& lb = fx->loop_bands[li];
        const std::uint32_t a = lb.start[static_cast<std::size_t>(y)], b_end = lb.start[static_cast<std::size_t>(y) + 1];
        if (a == b_end) return;
        const auto& lp = *loops[li];
        const std::size_t n = lp.size();
        for (std::uint32_t k = a; k < b_end; ++k) {
          const std::size_t i = lb.edges[k];
          const Point pa = lp[i == 0 ? n - 1 : i - 1], pc = lp[i];
          if ((static_cast<double>(pa.y) > yc) != (static_cast<double>(pc.y) > yc))
            xs.push_back(static_cast<double>(pa.x) + (yc - static_cast<double>(pa.y)) * static_cast<double>(pc.x - pa.x) / static_cast<double>(pc.y - pa.y));
        }
        std::sort(xs.begin(), xs.end());
      };
      scan_loop(0);
      std::size_t k = 0;
      for (int x = 0; x < fx->ir_w; ++x) {
        const double xc = x_base + static_cast<double>(x) * cell_d;
        while (k < xs.size() && xs[k] <= xc) ++k;
        if (rrow[x] == 255) rrow[x] = ((xs.size() - k) & 1u) != 0 ? 1 : 0;
      }
      for (std::size_t li = 1; li < loops.size(); ++li) {
        scan_loop(li);
        if (xs.empty()) continue;
        const std::size_t s0 = xs.size() & 1u;
        if (s0 == 1) {
          int x1 = std::min(fx->ir_w - 1, static_cast<int>(std::ceil((xs[0] - x_base) * inv_cell)));
          while (x1 >= 0 && x_base + static_cast<double>(x1) * cell_d >= xs[0]) --x1;
          for (int x = 0; x <= x1; ++x)
            if (rrow[x] == 1) rrow[x] = 0;
        }
        for (std::size_t m = s0; m + 1 < xs.size(); m += 2) {
          int x0 = std::max(0, static_cast<int>(std::floor((xs[m] - x_base) * inv_cell)));
          int x1 = std::min(fx->ir_w - 1, static_cast<int>(std::ceil((xs[m + 1] - x_base) * inv_cell)));
          while (x0 <= x1 && x_base + static_cast<double>(x0) * cell_d < xs[m]) ++x0;
          while (x1 >= x0 && x_base + static_cast<double>(x1) * cell_d >= xs[m + 1]) --x1;
          for (int x = x0; x <= x1; ++x)
            if (rrow[x] == 1) rrow[x] = 0;
        }
      }
    }
  }
  fx->via_mask = b.vias_tented ? 0 : b.pad_to_mask_clearance;
  std::vector<std::vector<Shape>> pad_sh_cache(b.pads.size());
  auto get_pad_shapes = [&](std::size_t pi) -> const std::vector<Shape>& {
    if (pad_sh_cache[pi].empty()) pad_sh_cache[pi] = drc::pad_shapes(b.pads[pi]);
    return pad_sh_cache[pi];
  };
  const model::LayerMask outer_masks[2] = {model::layer_bit(0), model::layer_bit(b.copper_count() - 1)};
  std::unique_ptr<index::UniformGrid> outer_pad_grid[2];
  for (int side = 0; side < 2; ++side) {
    outer_pad_grid[side] = std::make_unique<index::UniformGrid>(fx->bounds, cell, b.pads.size() + 16);
    const model::LayerMask om = outer_masks[side];
    for (std::size_t qi = 0; qi < b.pads.size(); ++qi) {
      const auto& q = b.pads[qi];
      if (q.net <= 0 || !(q.copper & om)) continue;
      const Coord reach = std::max(q.size_x, q.size_y);
      outer_pad_grid[side]->insert(static_cast<int>(qi), geom::Box{q.pos.x - reach, q.pos.y - reach, q.pos.x + reach, q.pos.y + reach});
    }
    outer_pad_grid[side]->freeze();
  }
  for (int side = 0; side < 2; ++side) {
    fx->agrid[side] = std::make_unique<index::UniformGrid>(fx->bounds, cell, b.pads.size() + 16, true);
    const char* mask = side == 0 ? "F.Mask" : "B.Mask";
    for (std::size_t pi = 0; pi < b.pads.size(); ++pi) {
      const auto& pad = b.pads[pi];
      bool has = false;
      for (const auto& ln : pad.layers)
        if (ln == mask || ln == "*.Mask" || ln == "F&B.Mask") {
          has = true;
          break;
        }
      if (!has) continue;
      FixedBoardData::Aperture a;
      a.shapes = get_pad_shapes(pi);
      Coord mm = pad.mask_margin;
      if (mm == INT64_MIN) mm = b.footprints[static_cast<std::size_t>(pad.footprint)].mask_margin;
      if (mm == INT64_MIN) mm = b.pad_to_mask_clearance;
      a.margin = mm < 0 ? std::min<Coord>(std::max<Coord>(b.pad_to_mask_clearance, 0) + (-mm) / 5, std::max<Coord>(b.pad_to_mask_clearance, 600'000)) : mm;
      a.net = pad.net;
      a.pad = true;
      for (const auto& sh : a.shapes) a.box.add(sh.box);
      a.box = a.box.inflated(a.margin);
      outer_pad_grid[side]->query_until_frozen(a.box.inflated(1), [&](int qid) {
        const auto& q = b.pads[static_cast<std::size_t>(qid)];
        if (q.net == pad.net) return false;
        const Coord reach = std::max(q.size_x, q.size_y);
        if (const geom::Box near = a.box.inflated(reach); q.pos.x < near.x0 || q.pos.x > near.x1 || q.pos.y < near.y0 || q.pos.y > near.y1) return false;
        for (const auto& qs : get_pad_shapes(static_cast<std::size_t>(qid))) {
          for (const auto& u : a.shapes)
            if (geom::closer_than(qs, u, a.margin)) {
              a.bridged = true;
              return true;
            }
        }
        return false;
      });
      fx->agrid[side]->insert(static_cast<int>(fx->apertures[side].size()), a.box);
      fx->apertures[side].push_back(std::move(a));
    }
  }
  for (auto& [side, sh, net] : fp_openings) {
    FixedBoardData::Aperture a;
    a.shapes = {sh};
    a.margin = 0;
    a.net = net;
    a.box = sh.box;
    fx->agrid[side]->insert(static_cast<int>(fx->apertures[side].size()), a.box);
    fx->apertures[side].push_back(std::move(a));
  }
  fx->agrid[0]->freeze();
  fx->agrid[1]->freeze();
  static constexpr int kAdv21[95] = {
      16, 10, 16, 21, 20, 24, 26, 10, 14, 14, 16, 26, 10, 26, 10, 22,
      20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 10, 10, 26, 26, 26, 18,
      27, 18, 21, 21, 21, 19, 18, 21, 22, 10, 16, 21, 17, 24, 22, 22,
      21, 22, 21, 20, 16, 22, 18, 24, 20, 18, 20, 14, 14, 14, 12, 16,
      8, 19, 19, 18, 19, 18, 12, 19, 19, 10, 10, 17, 11, 28, 19, 19,
      19, 19, 13, 17, 12, 19, 16, 22, 17, 16, 17, 14, 20, 14, 15,
  };
  for (const auto& t : b.texts) {
    if (t.hidden || t.text.empty()) continue;
    const int l = b.copper_index(t.layer);
    const int mask_side = t.layer == "F.Mask" ? 0 : t.layer == "B.Mask" ? 1 : -1;
    if (l < 0 && mask_side < 0) continue;
    std::vector<double> widths(1, 0.0);
    for (std::size_t i = 0; i < t.text.size(); ++i) {
      const unsigned char ch = static_cast<unsigned char>(t.text[i]);
      if (ch == '\n') {
        widths.push_back(0.0);
        continue;
      }
      if ((ch & 0xC0) == 0x80) continue;
      widths.back() += ch >= 32 && ch < 127 ? kAdv21[ch - 32] / 21.0 : 1.0;
    }
    const Coord h = std::max<Coord>(std::max(t.height, t.width), 300'000), cw = h, th = std::max<Coord>(t.thickness, 100'000);
    const double pitchl = 1.62 * static_cast<double>(h);
    const Coord H = static_cast<Coord>(static_cast<double>(widths.size() - 1) * pitchl) + h;
    const Coord ytop = t.justify_v < 0 ? 0 : t.justify_v > 0 ? -H : -H / 2;
    for (std::size_t li = 0; li < widths.size(); ++li) {
      const Coord W = static_cast<Coord>(widths[li] * static_cast<double>(cw));
      if (W <= 0) continue;
      Coord x0 = t.justify_h < 0 ? 0 : t.justify_h > 0 ? -W : -W / 2;
      if (t.mirror) x0 = -x0 - W;
      const Coord y0 = ytop + static_cast<Coord>(static_cast<double>(li) * pitchl), y1 = y0 + h * 105 / 100;
      const Coord m = th + h * 15 / 100;
      std::vector<Point> pts = {{x0 - m, y0 - m}, {x0 + W + m, y0 - m}, {x0 + W + m, y1 + m}, {x0 - m, y1 + m}};
      for (auto& p : pts) p = t.pos + geom::rotate(p, t.angle);
      if (l >= 0) fx->texts.emplace_back(l, Shape::polygon(pts, 0));
      else fx->mask_open[mask_side].push_back(Shape::polygon(pts, gexp));
    }
  }
  for (const auto& z : b.zones)
    if (z.rule_area && (z.keepout_tracks || z.keepout_vias) && !z.outline.empty() && z.outline.front().size() >= 3) {
      Shape ko = Shape::polygon(z.outline.front(), 0);
      fx->keepouts_box.add(ko.box);
      fx->keepouts.push_back({std::move(ko), z.copper, z.keepout_tracks, z.keepout_vias});
    }
  for (int side = 0; side < 2; ++side) {
    fx->mask_open_box100k[side].reserve(fx->mask_open[side].size());
    for (const auto& m : fx->mask_open[side]) {
      const geom::Box b100 = m.box.inflated(100'000);
      fx->mask_open_box100k[side].push_back(b100);
      fx->mask_open_union[side].add(b100);
    }
  }
  fx->texts_by_layer.resize(static_cast<std::size_t>(nl_init));
  fx->texts_box.resize(static_cast<std::size_t>(nl_init));
  for (const auto& [l, t] : fx->texts) {
    if (l >= 0 && l < nl_init) {
      fx->texts_box[static_cast<std::size_t>(l)].add(t.box);
      fx->texts_by_layer[static_cast<std::size_t>(l)].push_back(t);
    }
  }
  return fx;
}

Obstacles::Obstacles(model::Board& board, const model::DesignRules& rules, std::shared_ptr<const FixedBoardData> shared_fixed)
    : b_(board), r_(rules), fx_(shared_fixed ? std::move(shared_fixed) : build_fixed(board, board.infer_graphic_nets)) {
  cm_.items = fx_->cm.items;
  cm_.holes = fx_->cm.holes;
  re_ = std::make_unique<drc::RuleEngine>(b_, r_);
  reach_ = std::max<Coord>(re_->max_clearance(), 1'000'000) + 2'000'000;
  // Non-plated holes are board edges for KiCad's copper_edge_clearance (verified on PCBench ErgoDone).
  const Coord rec = re_->router_edge_clearance();
  for (auto& h : cm_.holes) {
    if (!h.plated) h.clearance = std::max(h.clearance, rec);
    max_hole_local_ = std::max(max_hole_local_, h.clearance);
  }
  item_hole_ = fx_->item_hole;
  via_mask_ = fx_->via_mask;
  const Coord cell = 1'048'576;
  rgrid_ = std::make_unique<index::UniformGrid>(fx_->bounds, cell, 1024);
  rhgrid_ = std::make_unique<index::UniformGrid>(fx_->bounds, cell, 256);
  setup_coupling();
}

// The pair gap each pair net's tracks must keep on each layer, from the last diff_pair_gap rule (not ignored) with a minimum or a
// maximum that matches a track of the net there, as the DRC's coupling check takes it (drc.cpp, check_diff_pairs). A rule that
// depends on the place is taken as it matches a track anywhere.
void Obstacles::setup_coupling() {
  const bool any = std::any_of(r_.custom.begin(), r_.custom.end(), [](const model::CustomRule& c) {
    return c.severity != "ignore" && std::any_of(c.constraints.begin(), c.constraints.end(), [](const model::Constraint& k) {
             return k.type == "diff_pair_gap" && (k.min || k.max);
           });
  });
  if (!any) return;
  const int nl = b_.copper_count();
  gap_bounds_.assign(b_.nets.size() * static_cast<std::size_t>(nl), {});
  for (const auto& n : b_.nets) {
    if (n.id == 0 || re_->dp_partner(n.id) == 0) continue;
    for (int l = 0; l < nl; ++l) {
      drc::CopperItem probe;
      probe.kind = drc::ItemKind::Track;
      probe.net = n.id;
      probe.layers = model::layer_bit(l);
      const int ri = re_->last_rule_with(probe, l, "diff_pair_gap");
      if (ri < 0 || re_->rule(ri).severity == "ignore") continue;
      const model::Constraint* k = nullptr;
      for (const auto& x : re_->rule(ri).constraints)
        if (x.type == "diff_pair_gap") k = &x;
      if (!k->min && !k->max) continue;
      gap_bounds_[static_cast<std::size_t>(n.id) * static_cast<std::size_t>(nl) + static_cast<std::size_t>(l)] = GapBounds{k->min, k->max, true};
      coupling_on_ = true;
    }
  }
  if (!coupling_on_) return;
  net_tracks_.assign(b_.nets.size(), {});
  for (std::size_t i = 0; i < cm_.items.size(); ++i)
    if (cm_.items[i].kind == drc::ItemKind::Track && static_cast<std::size_t>(cm_.items[i].net) < net_tracks_.size() &&
        !b_.tracks[static_cast<std::size_t>(cm_.items[i].index)].tuning_pattern)  // KiCad does not couple a tuning pattern's tracks
      net_tracks_[static_cast<std::size_t>(cm_.items[i].net)].push_back(static_cast<int>(i));
}

// KiCad's diff-pair coupling (drc/coupling.hpp, doc 05 §59) for a new track of `net`: against each track of the partner on the layer
// that it would couple with (parallel, overlapping, nothing between them) at a gap outside the rule's, by more than the DRC epsilon.
// A routed partner track is rippable (1, owner appended) when `ignore_routed`; otherwise, and for fixed copper, the track is blocked.
int Obstacles::coupling_state(Point a, Point b, int layer, Coord width, model::NetId net, bool ignore_routed, std::vector<int>* owners) const {
  if (!coupling_on_ || net <= 0 || static_cast<std::size_t>(net) >= net_tracks_.size() || a == b) return 0;
  const int nl = b_.copper_count();
  const GapBounds& gb = gap_bounds_[static_cast<std::size_t>(net) * static_cast<std::size_t>(nl) + static_cast<std::size_t>(layer)];
  if (!gb.set) return 0;
  const model::NetId q = re_->dp_partner(net);
  if (q <= 0 || static_cast<std::size_t>(q) >= net_tracks_.size()) return 0;
  constexpr Coord kEpsilon = 500;  // KiCad's DRC epsilon
  const bool positive = re_->dp_positive(net);
  int state = 0;
  for (const int id : net_tracks_[static_cast<std::size_t>(q)]) {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || !(it.layers & model::layer_bit(layer))) continue;
    const auto& t = b_.tracks[static_cast<std::size_t>(it.index)];
    const auto c = positive ? drc::couple(a, b, width, t.a, t.b, t.width) : drc::couple(t.a, t.b, t.width, a, b, width);
    if (!c || !((gb.min && c->gap < *gb.min - kEpsilon) || (gb.max && c->gap > *gb.max + kEpsilon))) continue;
    // Coupled only if nothing else on the layer lies between the nearest points (KiCad's exclusions: the two tracks, items touching
    // the coupled ends, pads that either track leaves). Pad holes on layers without the pad's copper are not looked at: stricter.
    const Shape line = Shape::segment(c->near_n, c->near_p, 0);
    const Point ends[4] = {c->na, c->nb, c->pa, c->pb};
    bool hidden = false;
    auto test_hidden = [&](int j) {
      if (hidden || j == id) return;
      const auto& o = cm_.items[static_cast<std::size_t>(j)];
      if (o.removed || o.kind == drc::ItemKind::Zone || !(o.layers & model::layer_bit(layer))) return;
      auto touches = [&](Point pt) {
        return std::any_of(o.shapes.begin(), o.shapes.end(), [&](const Shape& sh) { return geom::closer_than_disk(sh, pt, 0, 1); });
      };
      if (o.kind == drc::ItemKind::Track || o.kind == drc::ItemKind::Arc || o.kind == drc::ItemKind::Via) {
        if (std::any_of(std::begin(ends), std::end(ends), touches)) return;
      } else if (o.kind == drc::ItemKind::Pad) {
        if (touches(a) != touches(b) || touches(t.a) != touches(t.b)) return;
      }
      hidden = std::any_of(o.shapes.begin(), o.shapes.end(), [&](const Shape& sh) { return geom::closer_than(line, sh, 1); });
    };
    fx_->fgrid[static_cast<std::size_t>(layer)]->query_frozen(line.box, test_hidden);
    if (!hidden) rgrid_->query(line.box, test_hidden);
    if (hidden) continue;
    if (ignore_routed && is_rippable(it.owner)) {
      state = 1;
      if (owners) owners->push_back(it.owner);
    } else {
      return 2;
    }
  }
  return state;
}

bool Obstacles::via_keeps_off(const drc::CopperItem& it) const {
  if (!vias_off_pads_ || pad_via_exempt_ || it.kind != drc::ItemKind::Pad || std::popcount(it.layers) != 1) return false;
  const auto& p = b_.pads[static_cast<std::size_t>(it.index)];
  return std::min(p.size_x, p.size_y) < vias_off_pads_max_;
}

bool Obstacles::inside_exact_linear(Point p) const {
  if (!geom::point_in_polygon(p, fx_->outline)) return false;
  for (const auto& c : fx_->cutouts)
    if (geom::point_in_polygon(p, c)) return false;
  return true;
}

bool Obstacles::inside_exact(Point p) const {
  const Coord off = p.y - fx_->bounds.y0;
  if (fx_->loop_bands.empty() || off < 0) return inside_exact_linear(p);
  const std::size_t row = static_cast<std::size_t>(static_cast<std::uint64_t>(off) >> kIrShift);
  if (row >= static_cast<std::size_t>(fx_->ir_h)) return inside_exact_linear(p);
  for (std::size_t li = 0; li < fx_->loop_bands.size(); ++li) {
    const auto& lb = fx_->loop_bands[li];
    const bool in = geom::point_in_polygon_edges(p, li == 0 ? fx_->outline : fx_->cutouts[li - 1], lb.edges.data() + lb.start[row], lb.start[row + 1] - lb.start[row]);
    if (li == 0 ? !in : in) return false;
  }
  return true;
}

bool Obstacles::inside_board(Point p, Coord margin) const {
  if (fx_->outline.empty()) return true;
  if (!fx_->inside_raster.empty()) {
    const Coord dx = p.x - fx_->bounds.x0, dy = p.y - fx_->bounds.y0;
    if (dx < 0 || dy < 0) return false;
    const Coord cx = static_cast<Coord>(static_cast<std::uint64_t>(dx) >> kIrShift);
    const Coord cy = static_cast<Coord>(static_cast<std::uint64_t>(dy) >> kIrShift);
    if (cx >= fx_->ir_w || cy >= fx_->ir_h) return false;
    const std::uint8_t st = fx_->inside_raster[static_cast<std::size_t>(cy) * static_cast<std::size_t>(fx_->ir_w) + static_cast<std::size_t>(cx)];
    if (st == 0) return false;
    if (st == 2 && !inside_exact(p)) return false;
  } else if (!inside_exact(p)) {
    return false;
  }
  if (margin <= 0) return true;
  static thread_local Shape pt;
  pt.set_point(p, 0);
  bool ok = true;
  fx_->egrid->query_until_frozen(pt.box.inflated_nonempty(margin + 1), [&](int id) {
    if (geom::closer_than(pt, fx_->edge_segs[static_cast<std::size_t>(id)], margin)) {
      ok = false;
      return true;
    }
    return false;
  });
  return ok;
}

int Obstacles::copper_state(const Shape& s, const drc::CopperItem& probe, int layer, bool ignore_routed, std::vector<int>* owners) const {
  int state = 0;
  const Coord vfx = probe.kind == drc::ItemKind::Via ? std::max<Coord>(r_.via_fixed_clearance_extra, 0) : 0;  // fixed copper only (doc 20 §2.6)
  const geom::Box qbox = s.box.inflated_nonempty(re_->max_clearance() + vfx + 1);
  auto check_item = [&](int id) -> bool {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || !(it.layers & model::layer_bit(layer))) return false;
    if (soft_item(it)) return false;
    // A via or pad that removes unconnected copper (doc 05 §60) gets a ring back where copper of its net touches it: on a layer
    // where it has none, touching its hole; anywhere, for a new via, which spans every layer. No one checked that ring, so
    // the net's own copper keeps off.
    if (it.net == probe.net && probe.net != 0 && (it.bare_of >= 0 || (it.bare_part >= 0 && probe.kind == drc::ItemKind::Via))) {
      if (item_closer(s, it, 0)) {
        state = 2;
        return true;
      }
      return false;
    }
    if (it.net == probe.net && probe.net != 0 && !(probe.kind == drc::ItemKind::Via && via_keeps_off(it))) return false;
    Coord req = re_->clearance(probe, it, layer) + (it.owner < 0 ? vfx : 0);
    // Untented vias open the mask around themselves: other nets' copper must stay outside that opening.
    if (via_mask_ > 0 && (layer == 0 || layer == b_.copper_count() - 1)) {
      if (it.kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + (probe.kind == drc::ItemKind::Via ? via_mask_ : 0) + 1'000);
      else if (probe.kind == drc::ItemKind::Via && it.kind != drc::ItemKind::Zone) req = std::max(req, via_mask_ + 1'000);
    }
    if (item_closer(s, it, req)) {
      if (ignore_routed && is_rippable(it.owner)) {
        state = 1;
        if (owners) owners->push_back(it.owner);
        return false;
      }
      state = 2;
      return true;
    }
    return false;
  };
  fx_->fgrid[static_cast<std::size_t>(layer)]->query_until_frozen(qbox, check_item);
  if (state == 2) return 2;
  rgrid_->query_until(qbox, check_item);
  return state;
}

bool Obstacles::item_closer(const Shape& s, const drc::CopperItem& it, Coord req) const {
  if (it.kind == drc::ItemKind::Zone && !linear_zone_tests_) {
    const auto i = static_cast<std::size_t>(&it - cm_.items.data());
    if (i < fx_->fills->slot.size() && fx_->fills->slot[i] >= 0) return fx_->fills->index[static_cast<std::size_t>(fx_->fills->slot[i])].shape_closer(s, req);
  }
  for (const auto& u : it.shapes)
    if (geom::closer_than(s, u, req)) return true;
  return false;
}

int Obstacles::holes_edges_state(const Shape& s, model::NetId net, int layer, bool is_via_hole, Coord hole_r, bool ignore_routed,
                                 std::vector<int>* owners) const {
  // Copper (or a new via's hole) against other items' holes.
  int state = 0;
  const Coord hc = re_->router_hole_clearance();
  const Coord h2h = re_->router_hole_to_hole();
  const geom::Box hqbox = s.box.inflated_nonempty(std::max({hc, h2h, max_hole_local_}) + 1);
  auto check_hole = [&](int id) -> bool {
    const auto& h = cm_.holes[static_cast<std::size_t>(id)];
    if (h.removed) return false;
    bool hit = false;
    if (!(h.net == net && net != 0 && h.plated) && geom::closer_than(s, h.shape, std::max(hc, h.clearance))) hit = true;
    if (!hit && is_via_hole) {
      const Shape hole = Shape::point(s.pts[0], hole_r);
      if (geom::closer_than(hole, h.shape, h2h) || hole.pts[0] == h.shape.pts[0]) hit = true;
    }
    if (!hit) return false;
    const int owner = h.item >= 0 ? cm_.items[static_cast<std::size_t>(h.item)].owner : -1;
    if (ignore_routed && is_rippable(owner)) {
      state = 1;
      if (owners) owners->push_back(owner);
      return false;
    }
    state = 2;
    return true;
  };
  fx_->fhgrid->query_until_frozen(hqbox, check_hole);
  if (state == 2) return 2;
  rhgrid_->query_until(hqbox, check_hole);
  if (state == 2) return 2;
  // A new via's hole against copper of other nets (hole clearance).
  if (is_via_hole && hc > 0) {
    const Shape hole = Shape::point(s.pts[0], hole_r);
    const geom::Box vqbox = hole.box.inflated_nonempty(hc + 1);
    auto check_vcu = [&](int id) -> bool {
      const auto& it = cm_.items[static_cast<std::size_t>(id)];
      if (it.removed || it.kind == drc::ItemKind::Zone || (it.net == net && net != 0) || !(it.layers & model::layer_bit(layer))) return false;
      for (const auto& u : it.shapes)
        if (geom::closer_than(hole, u, hc)) {
          if (ignore_routed && is_rippable(it.owner)) {
            state = 1;
            if (owners) owners->push_back(it.owner);
            return false;
          }
          state = 2;
          return true;
        }
      return false;
    };
    fx_->fgrid[static_cast<std::size_t>(layer)]->query_until_frozen(vqbox, check_vcu);
    if (state == 2) return 2;
    rgrid_->query_until(vqbox, check_vcu);
    if (state == 2) return 2;
  }
  // Physical hole clearance (custom rules): the new copper against every hole, and a new via's hole against
  // every item's copper, fixed and routed, any net.
  state = std::max(state, physical_copper_state(s, is_via_hole ? drc::ItemKind::Via : drc::ItemKind::Track, net, layer, true, true, ignore_routed, owners));
  if (state == 2) return 2;
  state = std::max(state, physical_state(s, is_via_hole ? drc::ItemKind::Via : drc::ItemKind::Track, net, layer, true, true, ignore_routed, owners));
  if (state == 2) return 2;
  if (is_via_hole) {
    state = std::max(state, physical_hole_state(Shape::point(s.pts[0], hole_r), net, layer, true, true, ignore_routed, owners));
    if (state == 2) return 2;
  }
  // Board edge.
  const Coord ec = re_->router_edge_clearance();
  bool edge_ok = true;
  fx_->egrid->query_until_frozen(s.box.inflated_nonempty(ec + 1), [&](int id) {
    if (geom::closer_than(s, fx_->edge_segs[static_cast<std::size_t>(id)], ec)) {
      edge_ok = false;
      return true;
    }
    return false;
  });
  if (!edge_ok) return 2;
  // Pad solder-mask openings and copper text.
  bool ap_blocked = false;
  aperture_codes(s, layer, is_via_hole, [&](model::NetId n) {
    if (n == 0 || n != net) {
      ap_blocked = true;
      return true;
    }
    return false;
  });
  if (ap_blocked) return 2;
  // Keepouts and solder-mask openings.
  if (!fx_->keepouts.empty() && fx_->keepouts_box.inflated_nonempty(1).intersects(s.box))
    for (const auto& ko : fx_->keepouts)
      if ((ko.copper & model::layer_bit(layer)) && (is_via_hole ? ko.vias : ko.tracks) && geom::closer_than(s, ko.area, 1)) return 2;
  const int side = layer == 0 ? 0 : layer == b_.copper_count() - 1 ? 1 : -1;
  if (side >= 0 && !soft_mask_graphics_ && !fx_->mask_open[side].empty() && fx_->mask_open_union[side].intersects(s.box)) {
    const auto& mo = fx_->mask_open[side];
    const auto& mb = fx_->mask_open_box100k[side];
    for (std::size_t mi = 0; mi < mo.size(); ++mi)
      if (mb[mi].intersects(s.box) && geom::closer_than(s, mo[mi], 100'000)) return 2;
  }
  return state;
}

namespace {
// Reuse rule-probe storage to avoid per-check allocation. A stack supports nested legality checks;
// pooled items have stable addresses while the pool grows.
class Probe {
 public:
  Probe(drc::ItemKind kind, const Shape& s, model::NetId net, int layer, Coord width, Point pos) {
    if (depth_ == pool_.size()) {
      auto item = std::make_unique<drc::CopperItem>();
      item->shapes.resize(1);
      item->shapes[0].pts.reserve(2);
      item->index = -1;
      item->sub = 0;
      item->footprint = -1;
      item->owner = -1;
      item->removed = false;
      item->free_via = false;
      pool_.push_back(std::move(item));
    }
    item_ = pool_[depth_++].get();
    drc::CopperItem& p = *item_;
    p.kind = kind;
    p.net = net;
    p.layers = layer >= 0 ? model::layer_bit(layer) : 0;
    if (s.pts.size() == 1) {
      p.shapes[0].set_point(s.pts[0], s.r);
    } else {
      p.shapes[0] = s;
    }
    p.box = s.box;
    p.pos = pos;
    p.width = width;
  }
  ~Probe() { --depth_; }
  Probe(const Probe&) = delete;
  Probe& operator=(const Probe&) = delete;
  const drc::CopperItem& operator*() const { return *item_; }
  void set_layers(model::LayerMask m) const { item_->layers = m; }  // a via's span

 private:
  static thread_local std::vector<std::unique_ptr<drc::CopperItem>> pool_;
  static thread_local std::size_t depth_;
  drc::CopperItem* item_;
};
thread_local std::vector<std::unique_ptr<drc::CopperItem>> Probe::pool_;
thread_local std::size_t Probe::depth_ = 0;
// Routed hole checks do not nest, so one scratch disk per thread suffices.
const Shape& scratch_hole(Point c, Coord r) {
  static thread_local Shape h;
  h.set_point(c, r);
  return h;
}
// Track copper of a lattice disk for rule probes (rule checks do not nest).
const Shape& scratch_disk(Point c, Coord r) {
  static thread_local Shape d;
  d.set_point(c, r);
  return d;
}
int worst(int a, int c) { return std::max(a, c); }
}  // namespace

bool Obstacles::track_disallowed(const Shape& s, int layer, Coord width, model::NetId net) const {
  if (!re_->positional_disallow()) return false;
  const Probe pp(drc::ItemKind::Track, s, net, layer, width, s.pts[0]);
  return re_->probe_disallowed(*pp);
}

bool Obstacles::via_disallowed(Point p, Coord d, model::NetId net, int l0, int l1, model::ViaType type) const {
  if (!re_->positional_disallow()) return false;
  // A blind via over the whole stack is committed, written and judged by the DRC as a through via.
  if (type == model::ViaType::Blind && l0 <= 0 && l1 >= b_.copper_count() - 1) type = model::ViaType::Through;
  const Probe pp(drc::ItemKind::Via, scratch_disk(p, d / 2), net, -1, d, p);
  model::LayerMask span = 0;
  for (int l = std::max(0, l0); l <= std::min(l1, b_.copper_count() - 1); ++l) span |= model::layer_bit(l);
  pp.set_layers(span);
  return re_->probe_disallowed(*pp, type);
}

// Custom physical_hole_clearance rules hold between a hole and any other item's copper, whatever the nets
// (KiCad reports them as hole_clearance, also for a track of the hole's own net). `fixed` / `routed` select
// which existing items are tested; a conflict with routed copper is 1 when `soft` (owner appended), else 2.

// New copper `s` on `layer` against the holes of existing pads and vias.
int Obstacles::physical_copper_state(const Shape& s, drc::ItemKind kind, model::NetId net, int layer, bool fixed, bool routed, bool soft,
                                     std::vector<int>* owners) const {
  if (!re_->any_physical_hole_clearance()) return 0;
  const Probe pp(kind, s, net, layer, 2 * s.r, s.pts[0]);
  const drc::CopperItem& probe = *pp;
  int state = 0;
  const geom::Box qbox = s.box.inflated(re_->max_physical_hole_clearance() + 1);
  auto check_h = [&](int id) {
    if (state == 2) return;
    const auto& h = cm_.holes[static_cast<std::size_t>(id)];
    if (h.removed || h.item < 0) return;  // a hole without copper has no item for the rule's condition (as in the DRC)
    const auto& owner = cm_.items[static_cast<std::size_t>(h.item)];
    const bool is_routed = owner.owner >= 0;
    if (owner.removed || (is_routed ? !routed : !fixed) || !(owner.layers & model::layer_bit(layer))) return;
    const Coord req = re_->physical_hole_clearance(&owner, probe, layer);
    if (req <= 0 || !geom::closer_than(s, h.shape, req)) return;
    if (is_routed && soft && is_rippable(owner.owner)) {
      state = 1;
      if (owners) owners->push_back(owner.owner);
    } else {
      state = 2;
    }
  };
  if (fixed) fx_->fhgrid->query_frozen(qbox, check_h);
  if (state != 2 && (routed || has_unrippable_routed_)) rhgrid_->query(qbox, check_h);
  return state;
}

// A new via's hole against existing copper on `layer`.
int Obstacles::physical_hole_state(const Shape& hole, model::NetId net, int layer, bool fixed, bool routed, bool soft,
                                   std::vector<int>* owners) const {
  if (!re_->any_physical_hole_clearance()) return 0;
  const Probe pp(drc::ItemKind::Via, hole, net, layer, 2 * hole.r, hole.pts[0]);
  const drc::CopperItem& probe = *pp;
  int state = 0;
  const geom::Box qbox = hole.box.inflated(re_->max_physical_hole_clearance() + 1);
  auto check_it = [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    const bool is_routed = it.owner >= 0;
    if (it.removed || (is_routed ? !routed : !fixed) || !(it.layers & model::layer_bit(layer))) return;
    if (soft_item(it)) return;  // refilled after routing, around the new hole
    const Coord req = re_->physical_hole_clearance(&probe, it, layer);
    if (req <= 0) return;
    if (item_closer(hole, it, req)) {
      if (is_routed && soft && is_rippable(it.owner)) {
        state = 1;
        if (owners) owners->push_back(it.owner);
      } else {
        state = 2;
      }
    }
  };
  if (fixed) fx_->fgrid[static_cast<std::size_t>(layer)]->query_frozen(qbox, check_it);
  if (state != 2 && (routed || has_unrippable_routed_)) rgrid_->query(qbox, check_it);
  return state;
}

// Custom physical_clearance rules hold between any two items whatever their nets (KiCad reports them as clearance). A track meets the
// copper of its own net wherever it connects, so a pair with a track of one net is left out (the rule engine warns when a rule
// matches one); a via against a pad or via of its own net is not (no via in a pad, issue #64).
namespace {
bool own_net_contact(drc::ItemKind kind, const drc::CopperItem& it, model::NetId net) {
  return net != 0 && it.net == net && (kind == drc::ItemKind::Track || it.kind == drc::ItemKind::Track || it.kind == drc::ItemKind::Arc);
}
}  // namespace

int Obstacles::physical_state(const Shape& s, drc::ItemKind kind, model::NetId net, int layer, bool fixed, bool routed, bool soft,
                              std::vector<int>* owners) const {
  if (!re_->any_physical_clearance()) return 0;
  const Probe pp(kind, s, net, layer, 2 * s.r, s.pts[0]);
  const drc::CopperItem& probe = *pp;
  int state = 0;
  const geom::Box qbox = s.box.inflated(re_->max_physical_clearance() + 1);
  auto check_it = [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    const bool is_routed = it.owner >= 0;
    if (it.removed || (is_routed ? !routed : !fixed) || !(it.layers & model::layer_bit(layer))) return;
    if (soft_item(it) || own_net_contact(kind, it, net)) return;  // soft fills are refilled after routing
    const Coord req = re_->physical_clearance(probe, it, layer);
    if (req <= 0 || !item_closer(s, it, req)) return;
    if (is_routed && soft && is_rippable(it.owner)) {
      state = 1;
      if (owners) owners->push_back(it.owner);
    } else {
      state = 2;
    }
  };
  if (fixed) fx_->fgrid[static_cast<std::size_t>(layer)]->query_frozen(qbox, check_it);
  if (state != 2 && (routed || has_unrippable_routed_)) rgrid_->query(qbox, check_it);
  return state;
}

void Obstacles::physical_codes(const Shape& s, drc::ItemKind kind, model::NetId net, int layer, const std::function<void(model::NetId)>& hit) const {
  if (!re_->any_physical_clearance()) return;
  const Probe pp(kind, s, net, layer, 2 * s.r, s.pts[0]);
  const drc::CopperItem& probe = *pp;
  const geom::Box qbox = s.box.inflated(re_->max_physical_clearance() + 1);
  auto check_it = [&](int id) {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.owner >= 0 || it.removed || !(it.layers & model::layer_bit(layer)) || soft_item(it)) return;
    const Coord req = re_->physical_clearance(probe, it, layer);
    if (req <= 0 || !item_closer(s, it, req)) return;
    hit(own_net_contact(kind, it, it.net) ? it.net : 0);
  };
  fx_->fgrid[static_cast<std::size_t>(layer)]->query_frozen(qbox, check_it);
  if (has_unrippable_routed_) rgrid_->query(qbox, check_it);
}

int Obstacles::disk_state(Point p, int layer, Coord hw, model::NetId net, Coord margin, bool ignore_routed, std::vector<int>* owners) const {
  ++checks;
  if (!inside_board(p, 0)) {
    ++rej_outside;
    return 2;
  }
  const Shape s = Shape::point(p, hw + margin);
  const Probe pp(drc::ItemKind::Track, s, net, layer, 2 * hw, p);
  const drc::CopperItem& probe = *pp;
  int st = copper_state(s, probe, layer, ignore_routed, owners);
  if (st == 2) {
    ++rej_copper;
    return 2;
  }
  st = worst(st, holes_edges_state(s, net, layer, false, 0, ignore_routed, owners));
  if (st != 2 && track_disallowed(scratch_disk(p, hw), layer, 2 * hw, net)) st = 2;
  if (st == 2) ++rej_other;
  return st;
}

int Obstacles::segment_state(Point a, Point b, int layer, Coord width, model::NetId net, bool ignore_routed, std::vector<int>* owners) const {
  const Shape s = Shape::segment(a, b, width / 2);
  const Probe pp(drc::ItemKind::Track, s, net, layer, width, a);
  const drc::CopperItem& probe = *pp;
  const int st = copper_state(s, probe, layer, ignore_routed, owners);
  if (st == 2) return 2;
  const int st2 = worst(st, holes_edges_state(s, net, layer, false, 0, ignore_routed, owners));
  if (st2 == 2 || track_disallowed(s, layer, width, net)) return 2;
  return coupling_on_ ? worst(st2, coupling_state(a, b, layer, width, net, ignore_routed, owners)) : st2;
}

int Obstacles::via_state_span(Point p, Coord d, Coord drill, model::NetId net, Coord margin, bool ignore_routed, std::vector<int>* owners, int l0,
                              int l1, model::ViaType type) const {
  if (!inside_board(p, 0) || via_disallowed(p, d, net, l0, l1, type)) return 2;
  const Shape s = Shape::point(p, d / 2 + margin);
  int st = 0;
  for (int l = std::max(0, l0); l <= std::min(l1, b_.copper_count() - 1) && st != 2; ++l) {
    const Probe pp(drc::ItemKind::Via, s, net, l, d, p);
    const drc::CopperItem& probe = *pp;
    st = worst(st, copper_state(s, probe, l, ignore_routed, owners));
    if (st != 2) st = worst(st, holes_edges_state(s, net, l, true, drill / 2 + margin, ignore_routed, owners));
  }
  return st;
}

int Obstacles::via_state(Point p, Coord d, Coord drill, model::NetId net, Coord margin, bool ignore_routed, std::vector<int>* owners) const {
  if (!inside_board(p, 0) || via_disallowed(p, d, net, 0, b_.copper_count() - 1, model::ViaType::Through)) return 2;
  const Shape s = Shape::point(p, d / 2 + margin);
  int st = 0;
  for (int l = 0; l < b_.copper_count() && st != 2; ++l) {
    const Probe pp(drc::ItemKind::Via, s, net, l, d, p);
    const drc::CopperItem& probe = *pp;
    st = worst(st, copper_state(s, probe, l, ignore_routed, owners));
    if (st != 2) st = worst(st, holes_edges_state(s, net, l, true, drill / 2 + margin, ignore_routed, owners));
  }
  return st;
}

int Obstacles::add_track(int index, int owner) {
  const auto& t = b_.tracks[static_cast<std::size_t>(index)];
  drc::CopperItem it;
  it.kind = drc::ItemKind::Track;
  it.index = index;
  it.net = t.net;
  it.layers = model::layer_bit(t.layer);
  it.shapes = {Shape::segment(t.a, t.b, t.width / 2)};
  it.pos = t.a;
  it.width = t.width;
  it.box = it.shapes[0].box;
  it.owner = owner;
  const int id = static_cast<int>(cm_.items.size());
  rgrid_->insert(id, it.box);
  if (owner < 0) {
    has_unrippable_routed_ = true;
    const Coord cell = 1'048'576;
    if (!extra_fgrid_all_) {
      extra_fgrid_all_ = std::make_unique<index::UniformGrid>(fx_->bounds, cell, cm_.items.size() + 64);
      extra_fgrid_.resize(fx_->fgrid.size());
      for (std::size_t l = 0; l < extra_fgrid_.size(); ++l)
        extra_fgrid_[l] = std::make_unique<index::UniformGrid>(fx_->bounds, cell, cm_.items.size() + 64);
    }
    extra_fgrid_all_->insert(id, it.box);
    if (t.layer >= 0 && static_cast<std::size_t>(t.layer) < extra_fgrid_.size()) extra_fgrid_[static_cast<std::size_t>(t.layer)]->insert(id, it.box);
  }
  if (coupling_on_ && static_cast<std::size_t>(t.net) < net_tracks_.size()) net_tracks_[static_cast<std::size_t>(t.net)].push_back(id);
  cm_.items.push_back(std::move(it));
  item_hole_.push_back(-1);
  return id;
}

int Obstacles::add_via(int index, int owner) {
  const auto& v = b_.vias[static_cast<std::size_t>(index)];
  drc::CopperItem it;
  it.kind = drc::ItemKind::Via;
  it.index = index;
  it.net = v.net;
  for (int l = v.layer_top; l <= v.layer_bottom; ++l) it.layers |= model::layer_bit(l);
  it.shapes = {Shape::point(v.pos, v.size / 2)};
  it.pos = v.pos;
  it.width = v.size;
  it.box = it.shapes[0].box;
  drc::Hole h;
  h.shape = Shape::point(v.pos, v.drill / 2);
  h.item = static_cast<int>(cm_.items.size());
  h.via = index;
  h.net = v.net;
  h.pos = v.pos;
  it.owner = owner;
  const int id = static_cast<int>(cm_.items.size());
  const int hid = static_cast<int>(cm_.holes.size());
  rgrid_->insert(id, it.box);
  if (owner < 0) {
    has_unrippable_routed_ = true;
    const Coord cell = 1'048'576;
    if (!extra_fgrid_all_) {
      extra_fgrid_all_ = std::make_unique<index::UniformGrid>(fx_->bounds, cell, cm_.items.size() + 64);
      extra_fgrid_.resize(fx_->fgrid.size());
      for (std::size_t l = 0; l < extra_fgrid_.size(); ++l)
        extra_fgrid_[l] = std::make_unique<index::UniformGrid>(fx_->bounds, cell, cm_.items.size() + 64);
    }
    extra_fgrid_all_->insert(id, it.box);
    for (int l = v.layer_top; l <= v.layer_bottom; ++l)
      if (l >= 0 && static_cast<std::size_t>(l) < extra_fgrid_.size()) extra_fgrid_[static_cast<std::size_t>(l)]->insert(id, it.box);
  }
  cm_.items.push_back(std::move(it));
  item_hole_.push_back(hid);
  rhgrid_->insert(hid, h.shape.box);
  if (owner < 0) {
    if (!extra_fhgrid_) extra_fhgrid_ = std::make_unique<index::UniformGrid>(fx_->bounds, 1'048'576, cm_.holes.size() + 64);
    extra_fhgrid_->insert(hid, h.shape.box);
  }
  cm_.holes.push_back(std::move(h));
  return id;
}

void Obstacles::remove_item(int item) {
  auto& it = cm_.items[static_cast<std::size_t>(item)];
  if (it.removed) return;
  it.removed = true;
  rgrid_->erase(item, it.box);
  if (it.owner < 0 && extra_fgrid_all_) {
    extra_fgrid_all_->erase(item, it.box);
    for (std::size_t l = 0; l < extra_fgrid_.size(); ++l)
      if (it.layers & model::layer_bit(static_cast<int>(l))) extra_fgrid_[l]->erase(item, it.box);
  }
  if (static_cast<std::size_t>(item) < item_hole_.size()) {
    const int hid = item_hole_[static_cast<std::size_t>(item)];
    if (hid >= 0) {
      auto& h = cm_.holes[static_cast<std::size_t>(hid)];
      if (!h.removed) {
        h.removed = true;
        rhgrid_->erase(hid, h.shape.box);
        if (it.owner < 0 && extra_fhgrid_) extra_fhgrid_->erase(hid, h.shape.box);
      }
    }
  }
}

int Obstacles::bridged_mask_openings() const {
  int n = 0;
  for (const auto& side : fx_->apertures)
    for (const auto& a : side) n += a.bridged ? 1 : 0;
  return n;
}

int Obstacles::mask_openings_over_tracks() const {
  int n = 0;
  for (int side = 0; side < 2; ++side) {
    const int outer = side == 0 ? 0 : b_.copper_count() - 1;
    std::vector<std::uint8_t> hit(fx_->apertures[side].size(), 0);
    auto probe = [&](const Shape& s, model::NetId net) {
      fx_->agrid[side]->query_frozen(s.box.inflated(1), [&](int id) {
        const auto& a = fx_->apertures[side][static_cast<std::size_t>(id)];
        if (!a.pad || a.net == net || hit[static_cast<std::size_t>(id)]) return;
        for (const auto& u : a.shapes)
          if (geom::closer_than(s, u, a.margin)) {
            hit[static_cast<std::size_t>(id)] = 1;
            return;
          }
      });
    };
    for (const auto& t : b_.tracks)
      if (t.net > 0 && t.layer == outer) probe(Shape::segment(t.a, t.b, t.width / 2), t.net);
    for (const auto& v : b_.vias)
      if (v.net > 0 && v.layer_top <= outer && v.layer_bottom >= outer) probe(Shape::point(v.pos, v.size / 2), v.net);
    for (const auto h : hit) n += h;
  }
  return n;
}

int Obstacles::mask_graphics_over_pads() const {
  int n = 0;
  for (int side = 0; side < 2; ++side) {
    const model::LayerMask outer = model::layer_bit(side == 0 ? 0 : b_.copper_count() - 1);
    for (const auto& m : fx_->mask_open[side]) {
      bool over = false;
      for (const auto& q : b_.pads) {
        if (over) break;
        if (q.net <= 0 || !(q.copper & outer)) continue;
        const Coord reach = std::max(q.size_x, q.size_y);
        if (const geom::Box near = m.box.inflated(reach); q.pos.x < near.x0 || q.pos.x > near.x1 || q.pos.y < near.y0 || q.pos.y > near.y1) continue;
        for (const auto& qs : drc::pad_shapes(q))
          if (geom::closer_than(qs, m, 1)) {
            over = true;
            break;
          }
      }
      n += over ? 1 : 0;
    }
  }
  return n;
}

std::int32_t Obstacles::fixed_code(Point p, int layer, Coord hw, Coord margin, model::NetId probe_net, bool via_probe) const {
  if (!inside_board(p, 0)) return kBlocked;
  static thread_local Shape s;  // scratch disk; fixed_code does not re-enter
  s.set_point(p, hw + margin);
  const drc::ItemKind pkind = via_probe ? drc::ItemKind::Via : drc::ItemKind::Track;
  const bool fast_clr = re_->fast_clearance();
  std::optional<Probe> pp;
  if (!fast_clr) pp.emplace(pkind, s, probe_net, layer, 2 * hw, p);
  std::int32_t code = kFree;
  auto add_net = [&](model::NetId n) {
    if (n == 0) code = kBlocked;
    else if (code == kFree) code = n;
    else if (code != n) code = kBlocked;
    return code == kBlocked;
  };
  const Coord vfx = via_probe ? std::max<Coord>(r_.via_fixed_clearance_extra, 0) : 0;  // fixed copper only (doc 20 §2.6)
  const Coord fpad = std::max(re_->max_clearance() + vfx, via_mask_ > 0 ? 2 * via_mask_ + 1'000 : 0) + 1;
  const geom::Box fbox = s.box.inflated_nonempty(fpad);
  const geom::Box qfbox = s.box.inflated_nonempty(re_->max_clearance() + vfx + 1);
  auto check_fixed = [&](int id) -> bool {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || !it.box.intersects(fbox)) return false;
    if (soft_item(it)) return false;
    if (via_probe && via_keeps_off(it)) {
      const Coord rq = (fast_clr ? re_->clearance_fast_probe(pkind, probe_net, it, layer) : re_->clearance(**pp, it, layer)) + vfx;
      if (item_closer(s, it, rq)) {
        code = kBlocked;
        return true;
      }
    }
    if (it.net != 0 && code == it.net) return false;  // already known: only legal for this net
    Coord req = (fast_clr ? re_->clearance_fast_probe(pkind, probe_net, it, layer) : re_->clearance(**pp, it, layer)) + vfx;
    if (via_mask_ > 0 && (layer == 0 || layer == b_.copper_count() - 1) && it.kind != drc::ItemKind::Zone && it.kind != drc::ItemKind::Pad) {
      if (it.kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + (via_probe ? via_mask_ : 0) + 1'000);
      else if (via_probe) req = std::max(req, via_mask_ + 1'000);
    }
    if (item_closer(s, it, req)) add_net(it.net);
    return code == kBlocked;
  };
  fx_->fgrid[static_cast<std::size_t>(layer)]->query_until_frozen(qfbox, check_fixed);
  if (code != kBlocked && extra_fgrid_all_) extra_fgrid_[static_cast<std::size_t>(layer)]->query_until(qfbox, check_fixed);
  if (code == kBlocked) return code;
  aperture_codes(s, layer, via_probe, add_net);
  if (code == kBlocked) return code;
  const Coord hc = re_->router_hole_clearance();
  const geom::Box qhbox = s.box.inflated_nonempty(std::max(hc, max_hole_local_) + 1);
  auto check_fhole = [&](int id) -> bool {
    const auto& h = cm_.holes[static_cast<std::size_t>(id)];
    if (h.removed) return false;
    if (geom::closer_than(s, h.shape, std::max(hc, h.clearance))) {
      if (h.plated && h.net != 0) add_net(h.net);
      else code = kBlocked;
    }
    return code == kBlocked;
  };
  fx_->fhgrid->query_until_frozen(qhbox, check_fhole);
  if (code != kBlocked && extra_fhgrid_) extra_fhgrid_->query_until(qhbox, check_fhole);
  if (code == kBlocked) return code;
  if (re_->any_physical_hole_clearance() && physical_copper_state(s, via_probe ? drc::ItemKind::Via : drc::ItemKind::Track, probe_net, layer, true, false, false, nullptr) != 0)
    return kBlocked;
  if (re_->any_physical_clearance()) physical_codes(s, via_probe ? drc::ItemKind::Via : drc::ItemKind::Track, probe_net, layer, add_net);
  if (code == kBlocked) return code;
  const Coord ec = re_->router_edge_clearance();
  bool edge_ok = true;
  fx_->egrid->query_until_frozen(s.box.inflated_nonempty(ec + 1), [&](int id) {
    if (geom::closer_than(s, fx_->edge_segs[static_cast<std::size_t>(id)], ec)) {
      edge_ok = false;
      return true;
    }
    return false;
  });
  if (!edge_ok) return kBlocked;
  if (!fx_->keepouts.empty() && fx_->keepouts_box.inflated_nonempty(1).intersects(s.box))
    for (const auto& ko : fx_->keepouts)
      if ((ko.copper & model::layer_bit(layer)) && (via_probe ? ko.vias : ko.tracks) && geom::closer_than(s, ko.area, 1)) return kBlocked;
  const int side = layer == 0 ? 0 : layer == b_.copper_count() - 1 ? 1 : -1;
  if (side >= 0 && !soft_mask_graphics_ && !fx_->mask_open[side].empty() && fx_->mask_open_union[side].intersects(s.box)) {
    const auto& mo = fx_->mask_open[side];
    const auto& mb = fx_->mask_open_box100k[side];
    for (std::size_t mi = 0; mi < mo.size(); ++mi)
      if (mb[mi].intersects(s.box) && geom::closer_than(s, mo[mi], 100'000)) return kBlocked;
  }
  return code;
}

// Combine fixed-copper codes across layers in one query: any block or two different nets block.
// Layer-independent checks run once; fixed_via_code_reference retains the per-layer path.
std::int32_t Obstacles::fixed_via_code(Point p, Coord d, Coord drill, Coord margin, model::NetId probe_net) const {
  if (!inside_board(p, 0)) return kBlocked;
  const int nl = b_.copper_count();
  const Coord hw = d / 2;
  static thread_local Shape s;  // scratch disk
  s.set_point(p, hw + margin);
  std::int32_t code = kFree;
  auto add_net = [&](model::NetId n) {
    if (n == 0) code = kBlocked;
    else if (code == kFree) code = n;
    else if (code != n) code = kBlocked;
    return code == kBlocked;
  };
  {
    const bool fast_clr = re_->fast_clearance();
    std::optional<Probe> pp;
    if (!fast_clr) pp.emplace(drc::ItemKind::Via, s, probe_net, 0, 2 * hw, p);
    const model::LayerMask all = nl >= 64 ? ~model::LayerMask{0} : (model::LayerMask{1} << nl) - 1;
    const Coord vfx = std::max<Coord>(r_.via_fixed_clearance_extra, 0);  // a via against fixed copper (doc 20 §2.6)
    const Coord fpad = std::max(re_->max_clearance() + vfx, via_mask_ > 0 ? 2 * via_mask_ + 1'000 : 0) + 1;
    const geom::Box fbox = s.box.inflated_nonempty(fpad);
    const geom::Box qfbox = s.box.inflated_nonempty(re_->max_clearance() + vfx + 1);
    auto check_via_fixed = [&](int id) -> bool {
      const auto& it = cm_.items[static_cast<std::size_t>(id)];
      if (it.removed || !(it.layers & all) || !it.box.intersects(fbox)) return false;
      if (soft_item(it)) return false;
      if (via_keeps_off(it)) {
        Coord max_rq = -1;
        if (fast_clr) {
          max_rq = re_->clearance_fast_probe(drc::ItemKind::Via, probe_net, it, 0) + vfx;
        } else {
          for (int l = 0; l < nl; ++l) {
            if (!(it.layers & model::layer_bit(l))) continue;
            pp->set_layers(model::layer_bit(l));
            max_rq = std::max(max_rq, re_->clearance(**pp, it, l) + vfx);
          }
        }
        if (max_rq >= 0 && item_closer(s, it, max_rq)) {
          code = kBlocked;
          return true;
        }
      }
      if (it.net != 0 && code == it.net) return false;
      Coord max_req = -1;
      if (fast_clr) {
        max_req = re_->clearance_fast_probe(drc::ItemKind::Via, probe_net, it, 0) + vfx;
        if (via_mask_ > 0 && (it.layers & (model::layer_bit(0) | model::layer_bit(nl - 1))) && it.kind != drc::ItemKind::Zone && it.kind != drc::ItemKind::Pad)
          max_req = std::max(max_req, it.kind == drc::ItemKind::Via ? 2 * via_mask_ + 1'000 : via_mask_ + 1'000);
      } else {
        for (int l = 0; l < nl; ++l) {
          if (!(it.layers & model::layer_bit(l))) continue;
          pp->set_layers(model::layer_bit(l));
          Coord req = re_->clearance(**pp, it, l) + vfx;
          if (via_mask_ > 0 && (l == 0 || l == nl - 1) && it.kind != drc::ItemKind::Zone && it.kind != drc::ItemKind::Pad)
            req = std::max(req, it.kind == drc::ItemKind::Via ? 2 * via_mask_ + 1'000 : via_mask_ + 1'000);
          max_req = std::max(max_req, req);
        }
      }
      if (max_req >= 0 && item_closer(s, it, max_req)) {
        add_net(it.net);
        return code == kBlocked;
      }
      return false;
    };
    fx_->fgrid_all->query_until_frozen(qfbox, check_via_fixed);
    if (code != kBlocked && extra_fgrid_all_) extra_fgrid_all_->query_until(qfbox, check_via_fixed);
  }
  if (code == kBlocked) return code;
  for (int l = 0; l < nl && code != kBlocked; ++l) aperture_codes(s, l, true, add_net);
  if (code == kBlocked) return code;
  const Coord hc = re_->router_hole_clearance();
  const geom::Box qhbox = s.box.inflated_nonempty(std::max(hc, max_hole_local_) + 1);
  auto check_fhole = [&](int id) -> bool {
    const auto& h = cm_.holes[static_cast<std::size_t>(id)];
    if (h.removed) return false;
    if (geom::closer_than(s, h.shape, std::max(hc, h.clearance))) {
      if (h.plated && h.net != 0) add_net(h.net);
      else code = kBlocked;
    }
    return code == kBlocked;
  };
  fx_->fhgrid->query_until_frozen(qhbox, check_fhole);
  if (code != kBlocked && extra_fhgrid_) extra_fhgrid_->query_until(qhbox, check_fhole);
  if (code == kBlocked) return code;
  if (re_->any_physical_hole_clearance())
    for (int l = 0; l < nl; ++l)
      if (physical_copper_state(s, drc::ItemKind::Via, probe_net, l, true, false, false, nullptr) != 0) return kBlocked;
  if (re_->any_physical_clearance())
    for (int l = 0; l < nl && code != kBlocked; ++l) physical_codes(s, drc::ItemKind::Via, probe_net, l, add_net);
  if (code == kBlocked) return code;
  const Coord ec = re_->router_edge_clearance();
  bool edge_ok = true;
  fx_->egrid->query_until_frozen(s.box.inflated_nonempty(ec + 1), [&](int id) {
    if (geom::closer_than(s, fx_->edge_segs[static_cast<std::size_t>(id)], ec)) {
      edge_ok = false;
      return true;
    }
    return false;
  });
  if (!edge_ok) return kBlocked;
  const model::LayerMask copper = nl >= 64 ? ~model::LayerMask{0} : (model::LayerMask{1} << nl) - 1;
  if (!fx_->keepouts.empty() && fx_->keepouts_box.inflated_nonempty(1).intersects(s.box))
    for (const auto& ko : fx_->keepouts)
      if (ko.vias && (ko.copper & copper) && geom::closer_than(s, ko.area, 1)) return kBlocked;
  for (int side = 0; side < (nl > 1 ? 2 : 1) && !soft_mask_graphics_; ++side)
    if (!fx_->mask_open[side].empty() && fx_->mask_open_union[side].intersects(s.box)) {
      const auto& mo = fx_->mask_open[side];
      const auto& mb = fx_->mask_open_box100k[side];
      for (std::size_t mi = 0; mi < mo.size(); ++mi)
        if (mb[mi].intersects(s.box) && geom::closer_than(s, mo[mi], 100'000)) return kBlocked;
    }
  return via_hole_code(p, drill, margin, probe_net, code);
}

std::int32_t Obstacles::fixed_via_code_reference(Point p, Coord d, Coord drill, Coord margin, model::NetId probe_net) const {
  std::int32_t code = kFree;
  for (int l = 0; l < b_.copper_count(); ++l) {
    const std::int32_t c = fixed_code(p, l, d / 2, margin, probe_net, true);
    if (c == kBlocked) return kBlocked;
    if (c != kFree) {
      if (code == kFree) code = c;
      else if (code != c) return kBlocked;
    }
  }
  return via_hole_code(p, drill, margin, probe_net, code);
}

// Check the via hole against fixed holes and copper, continuing from the pad's code.
std::int32_t Obstacles::via_hole_code(Point p, Coord drill, Coord margin, model::NetId probe_net, std::int32_t code) const {
  // Hole to hole against fixed holes (any net).
  const Coord h2h = re_->router_hole_to_hole();
  static thread_local Shape hole;  // scratch disk: the via's hole
  hole.set_point(p, drill / 2 + margin);
  bool ok = true;
  const geom::Box qh2h = hole.box.inflated_nonempty(h2h + 1);
  auto check_h2h = [&](int id) -> bool {
    const auto& h = cm_.holes[static_cast<std::size_t>(id)];
    if (h.removed) return false;
    if (geom::closer_than(hole, h.shape, h2h) || hole.pts[0] == h.shape.pts[0]) {
      ok = false;
      return true;
    }
    return false;
  };
  fx_->fhgrid->query_until_frozen(qh2h, check_h2h);
  if (ok && extra_fhgrid_) extra_fhgrid_->query_until(qh2h, check_h2h);
  if (!ok) return kBlocked;
  if (re_->any_physical_hole_clearance())
    for (int l = 0; l < b_.copper_count(); ++l)
      if (physical_hole_state(hole, probe_net, l, true, false, false, nullptr) != 0) return kBlocked;
  const Coord hc = re_->router_hole_clearance();
  if (hc > 0) {
    const Shape& h = hole;
    const geom::Box qhc = h.box.inflated_nonempty(hc + 1);
    auto check_hc = [&](int id) -> bool {
      const auto& it = cm_.items[static_cast<std::size_t>(id)];
      if (it.removed || it.kind == drc::ItemKind::Zone) return false;
      if (it.net != 0 && code == it.net) return false;
      for (const auto& u : it.shapes)
        if (geom::closer_than(h, u, hc)) {
          if (it.net == 0) code = kBlocked;
          else if (code == kFree) code = it.net;
          else if (code != it.net) code = kBlocked;
          return code == kBlocked;
        }
      return false;
    };
    fx_->fgrid_all->query_until_frozen(qhc, check_hc);
    if (code != kBlocked && extra_fgrid_all_) extra_fgrid_all_->query_until(qhc, check_hc);
  }
  return code;
}

// The parts of routed_state, each 0 free, 1 conflict (owners appended), 2 blocked (when !soft).
// New copper against routed copper of other nets on `layer`.
int Obstacles::routed_copper_part(const Shape& s, int layer, model::NetId net, drc::ItemKind kind, bool soft, std::vector<int>* owners) const {
  const Probe pp(kind, s, net, layer, 2 * s.r, s.pts[0]);
  const drc::CopperItem& probe = *pp;
  int state = 0;
  rgrid_->query(s.box.inflated(re_->max_clearance() + 1), [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || !(it.layers & model::layer_bit(layer))) return;
    if (it.net == net && net != 0) return;
    Coord req = re_->clearance(probe, it, layer);
    if (via_mask_ > 0 && (layer == 0 || layer == b_.copper_count() - 1)) {
      if (it.kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + (kind == drc::ItemKind::Via ? via_mask_ : 0) + 1'000);
      else if (kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + 1'000);
    }
    for (const auto& u : it.shapes)
      if (geom::closer_than(s, u, req)) {
        if (soft && is_rippable(it.owner)) {
          state = 1;
          if (owners) owners->push_back(it.owner);
        } else {
          state = 2;
        }
        return;
      }
  });
  return state;
}

// New copper against routed vias' holes of other nets (hole clearance; vias span every layer).
int Obstacles::routed_via_holes_part(const Shape& s, model::NetId net, Coord hc, bool soft, std::vector<int>* owners) const {
  int state = 0;
  rgrid_->query(s.box.inflated(hc + 1), [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || it.kind != drc::ItemKind::Via || (it.net == net && net != 0)) return;
    if (geom::closer_than_disk(s, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, hc)) {
      if (soft && is_rippable(it.owner)) {
        state = 1;
        if (owners) owners->push_back(it.owner);
      } else {
        state = 2;
      }
    }
  });
  return state;
}

// A new via's hole against routed copper of other nets on `layer` (hole clearance).
int Obstacles::routed_hole_copper_part(const Shape& h, int layer, model::NetId net, Coord hc, bool soft, std::vector<int>* owners) const {
  int state = 0;
  rgrid_->query(h.box.inflated(hc + 1), [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || (it.net == net && net != 0) || !(it.layers & model::layer_bit(layer))) return;
    for (const auto& u : it.shapes)
      if (geom::closer_than(h, u, hc)) {
        if (soft && is_rippable(it.owner)) {
          state = 1;
          if (owners) owners->push_back(it.owner);
        } else {
          state = 2;
        }
        return;
      }
  });
  return state;
}

// A new via hole against routed vias' holes (hole to hole, any net).
int Obstacles::routed_hole_to_hole_part(const Shape& hole, bool soft, std::vector<int>* owners) const {
  const Coord h2h = re_->router_hole_to_hole();
  int state = 0;
  rgrid_->query(hole.box.inflated(h2h + 1), [&](int id) {
    if (state == 2) return;
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || it.kind != drc::ItemKind::Via) return;
    if (geom::closer_than_disk(hole, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, h2h)) {
      if (soft && is_rippable(it.owner)) {
        state = 1;
        if (owners) owners->push_back(it.owner);
      } else {
        state = 2;
      }
    }
  });
  return state;
}

int Obstacles::routed_state(const Shape& s, int layer, model::NetId net, drc::ItemKind kind, bool soft, std::vector<int>* owners,
                            bool via_hole, Coord hole_r) const {
  const Coord hc = re_->router_hole_clearance();
  const Coord h2h = via_hole ? re_->router_hole_to_hole() : 0;
  const Shape* hole = via_hole ? &scratch_hole(s.pts[0], hole_r) : nullptr;
  const bool fast_clr = re_->fast_clearance();
  std::optional<Probe> pp;
  if (!fast_clr) pp.emplace(kind, s, net, layer, 2 * s.r, s.pts[0]);
  const model::LayerMask lbit = model::layer_bit(layer);
  const bool outer = via_mask_ > 0 && (layer == 0 || layer == b_.copper_count() - 1);
  geom::Box qbox = s.box.inflated_nonempty(std::max(re_->max_clearance(), hc) + 1);
  if (via_hole) qbox.add(hole->box.inflated_nonempty(std::max(hc, h2h) + 1));
  geom::Box cbox = outer ? s.box.inflated_nonempty(std::max({re_->max_clearance(), hc, 2 * via_mask_ + 1'000}) + 1) : qbox;
  if (via_hole) cbox.add(hole->box.inflated_nonempty(std::max(hc, h2h) + 1));
  int state = 0;
  const bool stop_on_soft = soft && !owners && !unrippable_ && !has_unrippable_routed_;
  const bool is_disk = s.pts.size() == 1;
  // Single fused rgrid_ pass covering routed copper, routed via holes, hole-to-copper, and hole-to-hole.
  rgrid_->query_until(qbox, [&](int id) {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (it.removed || !it.box.intersects(cbox)) return false;
    const bool other_net = !(it.net == net && net != 0);
    bool hit = false;
    if (other_net && (it.layers & lbit)) {
      Coord req = fast_clr ? re_->clearance_fast_probe(kind, net, it, layer) : re_->clearance(**pp, it, layer);
      if (outer) {
        if (it.kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + (kind == drc::ItemKind::Via ? via_mask_ : 0) + 1'000);
        else if (kind == drc::ItemKind::Via) req = std::max(req, via_mask_ + 1'000);
      }
      if (is_disk) {
        const Point sp = s.pts[0];
        const Coord sr = s.r;
        for (const auto& u : it.shapes)
          if (geom::closer_than_disk(u, sp, sr, req)) {
            hit = true;
            break;
          }
      } else {
        for (const auto& u : it.shapes)
          if (geom::closer_than(s, u, req)) {
            hit = true;
            break;
          }
      }
    }
    if (!hit && hc > 0 && other_net && it.kind == drc::ItemKind::Via) {
      if (geom::closer_than_disk(s, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, hc)) hit = true;
    }
    if (!hit && via_hole && hc > 0 && other_net && (it.layers & lbit)) {
      const Point hp = hole->pts[0];
      const Coord hr = hole->r;
      for (const auto& u : it.shapes)
        if (geom::closer_than_disk(u, hp, hr, hc)) {
          hit = true;
          break;
        }
    }
    if (!hit && via_hole && it.kind == drc::ItemKind::Via) {
      if (geom::closer_than_disk(*hole, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, h2h)) hit = true;
    }
    if (!hit) return false;
    if (soft && is_rippable(it.owner)) {
      state = 1;
      if (owners) owners->push_back(it.owner);
      return stop_on_soft;
    }
    state = 2;
    return true;
  });
  if (state == 2) return state;
  state = std::max(state, physical_copper_state(s, kind, net, layer, false, true, soft, owners));
  if (state != 2) state = std::max(state, physical_state(s, kind, net, layer, false, true, soft, owners));
  if (state == 2 || !via_hole) return state;
  return std::max(state, physical_hole_state(*hole, net, layer, false, true, soft, owners));
}

int Obstacles::routed_via_state(const Shape& s, model::LayerMask layers, model::NetId net, bool soft, Coord hole_r) const {
  if (!layers) return 0;
  const int nl = b_.copper_count();
  const Coord hc = re_->router_hole_clearance();
  const Coord h2h = re_->router_hole_to_hole();
  const Shape& hole = scratch_hole(s.pts[0], hole_r);
  geom::Box qbox = s.box.inflated_nonempty(std::max(re_->max_clearance(), hc) + 1);
  qbox.add(hole.box.inflated_nonempty(std::max(hc, h2h) + 1));
  geom::Box cbox = via_mask_ > 0 ? s.box.inflated_nonempty(std::max({re_->max_clearance(), hc, 2 * via_mask_ + 1'000}) + 1) : qbox;
  cbox.add(hole.box.inflated_nonempty(std::max(hc, h2h) + 1));
  int state = 0;
  const bool stop_on_soft = soft && !unrippable_ && !has_unrippable_routed_;
  const bool is_disk = s.pts.size() == 1;
  {
    const bool fast_clr = re_->fast_clearance();
    std::optional<Probe> probe;
    // Single fused rgrid_ pass across all active layers and via-hole checks.
    rgrid_->query_until(qbox, [&](int id) {
      const auto& it = cm_.items[static_cast<std::size_t>(id)];
      if (it.removed || !it.box.intersects(cbox)) return false;
      const bool other_net = !(it.net == net && net != 0);
      bool hit = false;
      const model::LayerMask overlap = it.layers & layers;
      if (other_net && overlap) {
        if (fast_clr) {
          Coord req = re_->clearance_fast_probe(drc::ItemKind::Via, net, it, 0);
          if (via_mask_ > 0 && (overlap & (model::layer_bit(0) | model::layer_bit(nl - 1))))
            req = std::max(req, it.kind == drc::ItemKind::Via ? 2 * via_mask_ + 1'000 : via_mask_ + 1'000);
          if (is_disk) {
            const Point sp = s.pts[0];
            const Coord sr = s.r;
            for (const auto& u : it.shapes)
              if (geom::closer_than_disk(u, sp, sr, req)) {
                hit = true;
                break;
              }
          } else {
            for (const auto& u : it.shapes)
              if (geom::closer_than(s, u, req)) {
                hit = true;
                break;
              }
          }
          if (!hit && hc > 0) {
            const Point hp = hole.pts[0];
            const Coord hr = hole.r;
            for (const auto& u : it.shapes)
              if (geom::closer_than_disk(u, hp, hr, hc)) {
                hit = true;
                break;
              }
          }
        } else {
          if (!probe) probe.emplace(drc::ItemKind::Via, s, net, 0, 2 * s.r, s.pts[0]);
          for (model::LayerMask m = overlap; m && !hit; m &= m - 1) {
            const int l = std::countr_zero(m);
            if (l >= nl) break;
            probe->set_layers(model::layer_bit(l));
            Coord req = re_->clearance(**probe, it, l);
            if (via_mask_ > 0 && (l == 0 || l == nl - 1))
              req = std::max(req, it.kind == drc::ItemKind::Via ? 2 * via_mask_ + 1'000 : via_mask_ + 1'000);
            if (is_disk) {
              const Point sp = s.pts[0];
              const Coord sr = s.r;
              for (const auto& u : it.shapes)
                if (geom::closer_than_disk(u, sp, sr, req)) {
                  hit = true;
                  break;
                }
            } else {
              for (const auto& u : it.shapes)
                if (geom::closer_than(s, u, req)) {
                  hit = true;
                  break;
                }
            }
            if (!hit && hc > 0) {
              const Point hp = hole.pts[0];
              const Coord hr = hole.r;
              for (const auto& u : it.shapes)
                if (geom::closer_than_disk(u, hp, hr, hc)) {
                  hit = true;
                  break;
                }
            }
          }
        }
      }
      if (!hit && hc > 0 && other_net && it.kind == drc::ItemKind::Via) {
        if (geom::closer_than_disk(s, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, hc)) hit = true;
      }
      if (!hit && it.kind == drc::ItemKind::Via) {
        if (geom::closer_than_disk(hole, it.pos, b_.vias[static_cast<std::size_t>(it.index)].drill / 2, h2h)) hit = true;
      }
      if (!hit) return false;
      if (soft && is_rippable(it.owner)) {
        state = 1;
        return stop_on_soft;
      }
      state = 2;
      return true;
    });
  }
  if (state == 2) return state;
  if (re_->any_physical_hole_clearance() || re_->any_physical_clearance()) {
    for (model::LayerMask m = layers; m; m &= m - 1) {
      const int l = std::countr_zero(m);
      if (l >= nl) break;
      state = std::max(state, physical_copper_state(s, drc::ItemKind::Via, net, l, false, true, soft, nullptr));
      if (state != 2) state = std::max(state, physical_state(s, drc::ItemKind::Via, net, l, false, true, soft, nullptr));
      if (state != 2) state = std::max(state, physical_hole_state(hole, net, l, false, true, soft, nullptr));
      if (state == 2) return state;
    }
  }
  return state;
}

int Obstacles::routed_via_state_reference(const Shape& s, model::LayerMask layers, model::NetId net, bool soft, Coord hole_r) const {
  if (!layers) return 0;
  const Coord hc = re_->router_hole_clearance();
  const Shape& hole = scratch_hole(s.pts[0], hole_r);
  int state = 0;
  for (int l = 0; l < b_.copper_count(); ++l) {
    if (!(layers & model::layer_bit(l))) continue;
    state = std::max(state, routed_copper_part(s, l, net, drc::ItemKind::Via, soft, nullptr));
    if (state == 2) return state;
    if (hc > 0) state = std::max(state, routed_hole_copper_part(hole, l, net, hc, soft, nullptr));
    if (state == 2) return state;
    state = std::max(state, physical_copper_state(s, drc::ItemKind::Via, net, l, false, true, soft, nullptr));
    if (state != 2) state = std::max(state, physical_state(s, drc::ItemKind::Via, net, l, false, true, soft, nullptr));
    if (state != 2) state = std::max(state, physical_hole_state(hole, net, l, false, true, soft, nullptr));
    if (state == 2) return state;
  }
  if (hc > 0) state = std::max(state, routed_via_holes_part(s, net, hc, soft, nullptr));
  if (state == 2) return state;
  return std::max(state, routed_hole_to_hole_part(hole, soft, nullptr));
}

void Obstacles::routed_items_in(const geom::Box& box, std::vector<int>& out) const {
  rgrid_->query(box, [&](int id) {
    const auto& it = cm_.items[static_cast<std::size_t>(id)];
    if (!it.removed && it.box.intersects(box)) out.push_back(id);
  });
}

long double zone_fill_area(const drc::CopperModel& cm, const std::vector<int>& items) {
  long double a = 0;
  for (int z : items)
    for (const auto& sh : cm.items[static_cast<std::size_t>(z)].shapes) {
      const auto& p = sh.pts;
      long double s = 0;
      for (std::size_t i = 0, j = p.size() - 1; i < p.size(); j = i++)
        s += static_cast<long double>(p[j].x) * static_cast<long double>(p[i].y) - static_cast<long double>(p[i].x) * static_cast<long double>(p[j].y);
      a += s < 0 ? -s / 2 : s / 2;
    }
  return a;
}

}  // namespace tmk::route
