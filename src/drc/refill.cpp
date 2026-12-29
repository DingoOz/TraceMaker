// SPDX-License-Identifier: GPL-3.0-or-later
#include "drc/refill.hpp"

#include <algorithm>
#include <cmath>
#include <future>
#include <map>
#include <numbers>
#include <set>
#include <tuple>

#include "drc/connectivity.hpp"
#include "drc/copper.hpp"
#include "drc/rule_engine.hpp"
#include "geom/clip.hpp"
#include "index/uniform_grid.hpp"

namespace tmk::drc {

namespace {

using geom::Point;
using geom::Ring;
using geom::Rings;
using model::ZoneConnect;

constexpr Coord kMaxError = 5'000;      // BOARD_DESIGN_SETTINGS::m_MaxError default (ARC_HIGH_DEF)
constexpr Coord kExtraMargin = 500;     // ADVANCED_CFG::m_ExtraClearance (0.0005 mm)
constexpr Coord kMinWidthEpsilon = 1'000;  // fillCopperZone: features of exactly min_width survive pruning

Rings shapes_rings(const std::vector<geom::Shape>& shapes, Coord grow) {
  Rings out;
  for (const auto& s : shapes) {
    auto r = geom::shape_rings(s, grow, kMaxError);
    out.insert(out.end(), std::make_move_iterator(r.begin()), std::make_move_iterator(r.end()));
  }
  return out;
}

void append(Rings& to, Rings from) { to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end())); }

geom::Box rings_box(const Rings& rs) {
  geom::Box b;
  for (const auto& r : rs)
    for (const auto& p : r) b.add(p);
  return b;
}

// ZONE::HigherPriority for two copper zones that are no teardrops.
bool higher_priority(const model::Zone& a, const model::Zone& b) {
  if (a.priority != b.priority) return a.priority > b.priority;
  return a.uuid > b.uuid;
}

// EvalZoneConnection: the pad's own setting, else its footprint's, else the zone's; thru_hole_only is thermal
// for plated through holes and solid for every other pad.
ZoneConnect zone_connection(const model::Board& b, const model::Pad& pad, const model::Zone& zone) {
  ZoneConnect c = pad.zone_connect;
  if (c == ZoneConnect::Inherited && pad.footprint >= 0) c = b.footprints[static_cast<std::size_t>(pad.footprint)].zone_connect;
  if (c == ZoneConnect::Inherited) c = zone.connect;
  if (c == ZoneConnect::ThtThermal) c = pad.type == model::PadType::ThruHole ? ZoneConnect::Thermal : ZoneConnect::Full;
  return c;
}

Coord thermal_gap(const model::Pad& pad, const model::Zone& zone) { return pad.thermal_gap > 0 ? pad.thermal_gap : zone.thermal_gap; }

// The four spokes of a thermal pad (buildThermalSpokes), each as its polygon and its outer test point.
struct Spoke {
  Ring ring;
  Point test;
};
void spokes(const model::Pad& pad, const model::Zone& zone, std::vector<Spoke>& out) {
  Coord w = zone.thermal_bridge_width;
  if (pad.thermal_bridge_width > 0) w = std::max(pad.thermal_bridge_width, zone.min_thickness);
  w = std::min(w, std::min(pad.size_x, pad.size_y));  // a spoke wider than the pad is no thermal relief
  if (w < zone.min_thickness) return;
  const Coord half_w = w / 2;
  const bool circular = pad.shape == model::PadShape::Circle || (pad.shape == model::PadShape::Oval && pad.size_x == pad.size_y);
  double angle = pad.thermal_bridge_angle;
  if (angle < 0) angle = pad.shape == model::PadShape::Circle ? 45 : 90;
  // Box of the pad's copper and hole at the origin, unrotated, grown past the thermal gap.
  model::Pad local = pad;
  local.pos = {};
  local.angle = 0;
  local.drill_offset = {};
  geom::Box box;
  for (const auto& s : pad_shapes(local)) box.add(s.box);
  if (pad.drill_x > 0) box.add(geom::Box{-pad.drill_x / 2, -pad.drill_y / 2, pad.drill_x / 2, pad.drill_y / 2});
  box = box.inflated(thermal_gap(pad, zone) + kMaxError + zone.min_thickness / 2);
  const Point centre{(box.x0 + box.x1) / 2, (box.y0 + box.y1) / 2};
  const double hx = static_cast<double>(box.x1 - box.x0) / 2, hy = static_cast<double>(box.y1 - box.y0) / 2;
  const double base = circular ? 0 : angle;
  const Point shape_pos = pad.pos + geom::rotate(pad.drill_offset, pad.angle);
  for (int k = 0; k < 4; ++k) {
    const double a = geom::norm_deg(base + 90.0 * k);
    Point side, hit;
    if (a == 90.0 || a == 270.0) {
      side = {half_w, 0};
      hit = {0, geom::kiround((a == 90.0 ? 1 : -1) * hy)};  // EDA_ANGLE: dx = cos, dy = sin
    } else if (a == 0.0 || a == 180.0) {
      side = {0, half_w};
      hit = {geom::kiround((a == 0.0 ? 1 : -1) * hx), 0};
    } else {
      const double rad = a * std::numbers::pi / 180.0, dx = std::cos(rad), dy = std::sin(rad);
      const double tx = hx / std::abs(dx), ty = hy / std::abs(dy);
      if (tx < ty) {
        side = {0, geom::kiround(static_cast<double>(half_w) / std::cos(rad))};
        hit = {geom::kiround(dx * tx), geom::kiround(dy * tx)};
      } else {
        side = {geom::kiround(static_cast<double>(half_w) / std::sin(rad)), 0};
        hit = {geom::kiround(dx * ty), geom::kiround(dy * ty)};
      }
    }
    Ring r{centre + side, centre - side, centre + hit - side, centre + hit, centre + hit + side};
    Point test = centre + hit;
    auto place = [&](Point p) {
      if (circular) p = geom::rotate(p, angle);
      return shape_pos + geom::rotate(p, pad.angle);
    };
    for (auto& p : r) p = place(p);
    // Outer orientation: under the non-zero rule a reversed ring would cancel the fill it overlaps.
    if (geom::area(r) < 0) std::reverse(r.begin(), r.end());
    out.push_back({std::move(r), place(test)});
  }
}

class Filler {
 public:
  Filler(const model::Board& b, const model::DesignRules& r) : b_(b), re_(b, r), cm_(build_copper(b)) {
    re_.use_zone_clearance_overrides();
    for (std::size_t i = 0; i < cm_.items.size(); ++i) {
      const auto& it = cm_.items[i];
      if (it.kind == ItemKind::Pad && it.bare_of < 0) pad_item_.emplace(it.index, static_cast<int>(i));
    }
    for (std::size_t i = 0; i < cm_.holes.size(); ++i)
      if (cm_.holes[i].pad >= 0) pad_hole_.emplace(cm_.holes[i].pad, static_cast<int>(i));
    // Board area: every Edge.Cuts loop under the even-odd rule (outline less cut-outs, BOARD::GetBoardPolygonOutlines).
    // An outline that does not close is not used (ZONE_FILLER: m_brdOutlinesValid), at KiCad's chaining epsilon.
    bool closed = false;
    const auto loops = edge_loops(cm_.edges, 10'000, &closed);
    if (closed && !loops.empty()) board_ = geom::even_odd(loops);
    else warnings_.push_back("zone refill: the board outline does not close; fills are not clipped to it");
    for (const auto& c : r.custom)
      for (const auto& k : c.constraints)
        if (k.type == "zone_connection" || k.type == "thermal_relief_gap" || k.type == "thermal_spoke_width" ||
            k.type == "physical_clearance")
          warnings_.push_back("zone refill: rule '" + c.name + "': " + k.type + " is not applied" +
                              (k.type == "physical_clearance" ? " to zone fills (the router and the DRC keep it)" : ""));
    worst_ = re_.max_clearance() + kExtraMargin;
    // KiCad breaks priority ties by zone id; files from KiCad 5 and older give every zone the same one, and KiCad's
    // own refill of such boards then disagrees with this one (two PCBench boards, doc 05 §36).
    std::map<std::string, std::set<model::NetId>> nets_by_id;
    for (const auto& z : b.zones)
      if (fillable(z)) nets_by_id[z.uuid].insert(z.net);
    for (const auto& [id, nets] : nets_by_id)
      if (nets.size() > 1) {
        warnings_.push_back("zone refill: zones of different nets share one id (KiCad 5 or older file); KiCad's refill may differ");
        break;
      }
  }

  RefillResult run() {
    RefillResult res;
    res.board = b_;
    const int layers = b_.copper_count();
    fills_.assign(b_.zones.size(), std::vector<std::vector<geom::Polygon>>(static_cast<std::size_t>(layers)));
    fractured_.assign(b_.zones.size(), std::vector<Rings>(static_cast<std::size_t>(layers)));
    // Zones to fill on each layer, highest priority first: a zone knocks out the fills of higher-priority zones of
    // other nets, so those are filled before it (ZONE_FILLER::Fill's dependency order).
    std::vector<std::vector<int>> order(static_cast<std::size_t>(layers));
    for (std::size_t z = 0; z < b_.zones.size(); ++z) {
      const auto& zone = b_.zones[z];
      if (!fillable(zone)) continue;
      if (zone.hatched)
        warnings_.push_back("zone refill: hatched zone" + (zone.name.empty() ? std::string{} : " '" + zone.name + "'") +
                            ": the hatch is not redrawn, its stored fill is cut to the new solid fill");
      ++res.zones;
      for (int l = 0; l < layers; ++l)
        if (zone.copper & model::layer_bit(l)) order[static_cast<std::size_t>(l)].push_back(static_cast<int>(z));
    }
    for (auto& o : order)
      std::stable_sort(o.begin(), o.end(), [&](int a, int c) { return higher_priority(b_.zones[static_cast<std::size_t>(a)], b_.zones[static_cast<std::size_t>(c)]); });
    // Layers are independent: one task per layer, results stored by (zone, layer).
    std::vector<std::future<void>> tasks;
    for (int l = 0; l < layers; ++l)
      tasks.push_back(std::async(std::launch::async, [this, l, &order] {
        for (const int z : order[static_cast<std::size_t>(l)]) {
          auto polys = fill(z, l);
          Rings fracs;
          fracs.reserve(polys.size());
          for (const auto& poly : polys) fracs.push_back(geom::fracture(poly));
          fills_[static_cast<std::size_t>(z)][static_cast<std::size_t>(l)] = std::move(polys);
          fractured_[static_cast<std::size_t>(z)][static_cast<std::size_t>(l)] = std::move(fracs);
        }
      }));
    for (auto& t : tasks) t.get();

    // Write the fills into the copy, one fractured polygon per island, then remove islands without a pad.
    std::vector<std::uint8_t> refilled(b_.zones.size(), 0);
    for (const auto& o : order)
      for (const int z : o) refilled[static_cast<std::size_t>(z)] = 1;
    for (std::size_t z = 0; z < b_.zones.size(); ++z) {
      auto& zone = res.board.zones[z];
      if (zone.teardrop && !zone.rule_area) zone.fills.clear();
      if (!refilled[z]) continue;
      zone.fills.clear();
      for (int l = 0; l < layers; ++l)
        for (auto& ring : fractured_[z][static_cast<std::size_t>(l)]) zone.fills.emplace_back(l, std::move(ring));
    }
    res.islands_removed = remove_islands(res.board, refilled);
    res.warnings = std::move(warnings_);
    return res;
  }

 private:
  static bool fillable(const model::Zone& z) {
    return !z.rule_area && !z.teardrop && z.copper != 0 && !z.outline.empty() && !z.outline.front().empty();
  }

  Rings outline_rings(const model::Zone& z) const {
    Rings rs;
    for (const auto& o : z.outline)
      if (o.size() >= 3) rs.push_back(o);
    return geom::even_odd(rs);
  }

  CopperItem zone_item(int z, int layer) const {
    const auto& zone = b_.zones[static_cast<std::size_t>(z)];
    CopperItem it;
    it.kind = ItemKind::Zone;
    it.index = z;
    it.sub = -1;  // the zone itself, not one of its fill polygons (the rule engine caches only those)
    it.net = zone.net;
    it.layers = model::layer_bit(layer);
    it.shapes = {geom::Shape::polygon(zone.outline.front(), 0)};
    it.box = it.shapes.front().box;
    it.footprint = zone.footprint;
    return it;
  }

  std::vector<geom::Polygon> fill(int z, int layer) const {
    const auto& zone = b_.zones[static_cast<std::size_t>(z)];
    const model::LayerMask lb = model::layer_bit(layer);
    const CopperItem zit = zone_item(z, layer);
    const geom::Box zbox = zit.box.inflated(worst_);
    Rings extents = outline_rings(zone);
    if (!board_.empty()) extents = geom::intersect(extents, board_);
    if (extents.empty()) return {};
    Rings fill = extents;
    const bool zone_net = zone.net != 0;

    // Thermal reliefs (knockoutThermalReliefs).
    std::vector<int> thermal_pads, no_connection;
    Rings relief;
    // Coincident pads (USB-C's paired GND pins) count once, as KiCad's PAD_KNOCKOUT_KEY: otherwise each copy's
    // spokes would hold the other's test point and pass the spoke-to-spoke test.
    std::set<std::tuple<Coord, Coord, Coord, Coord, int, double, model::NetId>> seen;
    for (std::size_t i = 0; i < b_.pads.size(); ++i) {
      const auto& pad = b_.pads[i];
      const bool npth_hole = pad.type == model::PadType::NpThruHole && pad.drill_x > 0;
      if (!(pad.copper & lb) && !npth_hole) continue;
      const auto pi = pad_item_.find(static_cast<int>(i));
      const auto hi = pad_hole_.find(static_cast<int>(i));
      geom::Box pbox = pi != pad_item_.end() ? cm_.items[static_cast<std::size_t>(pi->second)].box : geom::Box{};
      if (hi != pad_hole_.end()) pbox.add(cm_.holes[static_cast<std::size_t>(hi->second)].shape.box);
      if (!pbox.intersects(zbox)) continue;
      if (pad.shape != model::PadShape::Custom) {
        Coord sx = pad.size_x, sy = pad.size_y;
        if (pad.shape == model::PadShape::Circle) sx = sy = std::max({pad.size_x, pad.size_y, pad.drill_x, pad.drill_y});
        if (!seen.emplace(pad.pos.x, pad.pos.y, sx, sy, static_cast<int>(pad.shape), pad.angle, pad.net).second) continue;
      }
      if (pad.net != zone.net || !zone_net) {
        no_connection.push_back(static_cast<int>(i));
        continue;
      }
      ZoneConnect c = zone_connection(b_, pad, zone);
      if (c == ZoneConnect::Thermal && !(pad.copper & lb)) c = ZoneConnect::None;
      if (c == ZoneConnect::Thermal) {
        if (pi == pad_item_.end()) continue;
        const auto& shapes = cm_.items[static_cast<std::size_t>(pi->second)].shapes;
        // Fast containment check avoids a full Clipper2::intersect when the pad already lies inside `fill`.
        bool hits = false;
        for (const auto& sh : shapes)
          if (!sh.pts.empty() && geom::contains(fill, sh.pts[0])) {
            hits = true;
            break;
          }
        if (!hits && geom::intersect(shapes_rings(shapes, 0), fill).empty()) continue;
        thermal_pads.push_back(static_cast<int>(i));
        append(relief, shapes_rings(shapes, thermal_gap(pad, zone)));
      } else if (c == ZoneConnect::None) {
        const Coord gap = std::max<Coord>(zone.clearance, 0);
        if (pi != pad_item_.end() && (cm_.items[static_cast<std::size_t>(pi->second)].layers & lb))  // FlashLayer
          append(relief, shapes_rings(cm_.items[static_cast<std::size_t>(pi->second)].shapes, gap));
        else if (hi != pad_hole_.end()) append(relief, geom::shape_rings(cm_.holes[static_cast<std::size_t>(hi->second)].shape, gap, kMaxError));
      }
    }
    if (!relief.empty()) fill = geom::subtract(fill, relief);

    // Clearances (buildCopperItemClearances).
    Rings holes;
    for (const int i : no_connection) {
      const auto& pad = b_.pads[static_cast<std::size_t>(i)];
      const auto pi = pad_item_.find(i);
      const auto hi = pad_hole_.find(i);
      const CopperItem* item = pi != pad_item_.end() ? &cm_.items[static_cast<std::size_t>(pi->second)] : nullptr;
      const bool flash = item && (item->layers & lb);  // PAD::FlashLayer: copper on the layer (CopperItem::bare_part)
      const bool has_hole = hi != pad_hole_.end();
      Coord gap = -1;
      if (item && (flash || (has_hole && pad.type == model::PadType::ThruHole))) gap = re_.clearance(zit, *item, layer);
      if (flash && gap >= 0) append(holes, shapes_rings(item->shapes, gap + kExtraMargin));
      if (has_hole) {
        if (pad.type == model::PadType::NpThruHole) gap = -1;
        CopperItem probe;  // NPTH pads without copper have no item: the rule engine sees a bare pad
        probe.kind = ItemKind::Pad;
        probe.index = i;
        probe.net = pad.net;
        probe.footprint = pad.footprint;
        probe.pos = pad.pos;
        const CopperItem& owner = item ? *item : probe;
        gap = std::max({gap, re_.physical_hole_clearance(&owner, zit, layer), re_.hole_clearance(&owner, zit, layer)});
        if (pad.type == model::PadType::NpThruHole && pad.drill_x != pad.drill_y) gap = std::max(gap, re_.edge_clearance(zit, layer));
        if (gap >= 0) append(holes, geom::shape_rings(cm_.holes[static_cast<std::size_t>(hi->second)].shape, gap + kExtraMargin, kMaxError));
      }
    }
    for (std::size_t i = 0; i < cm_.items.size(); ++i) {
      const auto& it = cm_.items[i];
      if (it.kind != ItemKind::Track && it.kind != ItemKind::Arc && it.kind != ItemKind::Via && it.kind != ItemKind::Graphic) continue;
      if (!(it.layers & lb) || !it.box.intersects(zbox)) continue;
      // A via that removes unconnected copper is joined to the zone only where the filler flashed it (zone_layer_overrides):
      // elsewhere it is knocked out like another net's, as its hole (the bare part's shape) where it has no copper.
      bool same_net = zone_net && it.net == zone.net;
      if (same_net && it.kind == ItemKind::Via) {
        const auto& via = b_.vias[static_cast<std::size_t>(it.index)];
        if ((conditional_layers(via) & lb) && !(via.zone_layers & lb)) same_net = false;
      }
      Coord gap = same_net ? -1 : re_.clearance(zit, it, layer);
      if (it.kind != ItemKind::Via) {
        if (gap >= 0) append(holes, shapes_rings(it.shapes, gap + kExtraMargin));
        continue;
      }
      if (gap > 0) append(holes, shapes_rings(it.shapes, gap + kExtraMargin));
      const auto& via = b_.vias[static_cast<std::size_t>(it.index)];
      gap = std::max(gap, re_.physical_hole_clearance(&it, zit, layer));
      if (!same_net) gap = std::max(gap, re_.hole_clearance(&it, zit, layer));
      if (gap >= 0) holes.push_back(geom::circle_ring(via.pos, via.drill / 2 + gap + kExtraMargin, kMaxError));
    }
    // The board edge at the edge clearance, line widths ignored; Margin graphics like the edge.
    {
      const Coord gap = re_.edge_clearance(zit, layer);
      if (gap >= 0)
        for (const auto* list : {&cm_.edges, &cm_.margins})
          for (const auto& e : *list)
            if (e.box.intersects(zbox)) append(holes, geom::shape_rings(e, gap + kExtraMargin, kMaxError));
    }
    // Keep-outs that forbid pours, at their outline; higher-priority zones of other nets, at clearance from
    // their new fill.
    for (std::size_t o = 0; o < b_.zones.size(); ++o) {
      if (static_cast<int>(o) == z) continue;
      const auto& other = b_.zones[o];
      if (!(other.copper & lb)) continue;
      if (other.rule_area) {
        if (other.keepout_pour && !other.outline.empty()) append(holes, outline_rings(other));
        continue;
      }
      if (other.teardrop || other.net == zone.net || !higher_priority(other, zone)) continue;
      const auto& of_polys = fills_[o][static_cast<std::size_t>(layer)];
      if (of_polys.empty()) continue;
      Rings of;
      for (const auto& poly : of_polys) {
        of.push_back(poly.outer);
        for (const auto& h : poly.holes) of.push_back(h);
      }
      if (!rings_box(of).intersects(zbox)) continue;
      const Coord gap = std::max<Coord>(0, re_.clearance(zit, zone_item(static_cast<int>(o), layer), layer));
      append(holes, geom::offset(of, gap + kExtraMargin + kMaxError, geom::Corners::Round, kMaxError));
    }
    holes = geom::unite(holes);

    // Spokes that reach the fill once clearances and minimum-width pruning are applied.
    const Coord half_min = zone.min_thickness / 2;
    const bool prune = half_min - kMinWidthEpsilon > kMinWidthEpsilon;
    std::vector<Spoke> sp;
    for (const int i : thermal_pads) spokes(b_.pads[static_cast<std::size_t>(i)], zone, sp);
    if (!sp.empty()) {
      Rings sub = geom::subtract(fill, holes);
      auto ring_hit = [](const Ring& r, Point p) -> int {  // 0 = out, 1 = strictly in, 2 = on boundary
        const std::size_t n = r.size();
        bool in = false;
        for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
          const Point a = r[j], b = r[i];
          if ((a.y > p.y && b.y > p.y) || (a.y < p.y && b.y < p.y)) continue;
          const Coord xmin = std::min(a.x, b.x), xmax = std::max(a.x, b.x);
          if (a.y == b.y) {
            if (p.x >= xmin && p.x <= xmax) return 2;
            continue;
          }
          if (p.x > xmax) continue;
          const bool straddle = (a.y > p.y) != (b.y > p.y);
          if (p.x < xmin) {
            if (straddle) in = !in;
            continue;
          }
          const auto o = geom::orient(a, b, p);
          if (o == 0) return 2;
          if (straddle && ((b.y > a.y) ? (o > 0) : (o < 0))) in = !in;
        }
        return in ? 1 : 0;
      };
      std::vector<std::uint8_t> sp_in_test(sp.size(), 0);
      if (prune) {
        // Morphological opening test is strictly local: edges further than 4*d from a spoke test point
        // cannot affect whether offset(offset(sub, -d), +d) contains that point. Clip `sub` to a local
        // box per spoke cluster (margin 6*d + 200 um) instead of offsetting the entire pour twice.
        const Coord d = half_min - kMinWidthEpsilon;
        const Coord margin = 6 * d + 200'000;
        std::vector<geom::Box> sub_boxes(sub.size());
        for (std::size_t ri = 0; ri < sub.size(); ++ri)
          for (const auto& p : sub[ri]) sub_boxes[ri].add(p);
        for (std::size_t s0 = 0; s0 < sp.size(); ) {
          geom::Box cbox;
          cbox.add(sp[s0].test);
          std::size_t s1 = s0 + 1;
          while (s1 < sp.size() && s1 - s0 < 4) {
            const Point p = sp[s1].test;
            if (std::abs(p.x - sp[s0].test.x) > 4'000'000 || std::abs(p.y - sp[s0].test.y) > 4'000'000) break;
            cbox.add(p);
            ++s1;
          }
          const geom::Box clip_box = cbox.inflated(margin);
          Rings local;
          for (std::size_t ri = 0; ri < sub.size(); ++ri)
            if (sub_boxes[ri].intersects(clip_box)) local.push_back(sub[ri]);
          if (!local.empty()) {
            local = geom::rect_clip(local, clip_box);
            if (!local.empty()) {
              local = geom::offset(local, -d, geom::Corners::Chamfer, kMaxError);
              if (!local.empty()) {
                local = geom::offset(local, d, geom::Corners::Chamfer, kMaxError);
                std::vector<geom::Box> lboxes(local.size());
                std::vector<int> lsign(local.size(), 0);
                for (std::size_t ri = 0; ri < local.size(); ++ri) {
                  if (local[ri].size() < 3) continue;
                  for (const auto& p : local[ri]) lboxes[ri].add(p);
                  lsign[ri] = geom::area(local[ri]) > 0 ? 1 : -1;
                }
                for (std::size_t s = s0; s < s1; ++s) {
                  const Point pt = sp[s].test;
                  int winding = 0;
                  bool on_b = false;
                  for (std::size_t ri = 0; ri < local.size(); ++ri) {
                    if (lsign[ri] == 0) continue;
                    const auto& tb = lboxes[ri];
                    if (pt.x < tb.x0 || pt.x > tb.x1 || pt.y < tb.y0 || pt.y > tb.y1) continue;
                    const int h = ring_hit(local[ri], pt);
                    if (h == 2) { on_b = true; break; }
                    if (h == 1) winding += lsign[ri];
                  }
                  if (on_b || winding > 0) sp_in_test[s] = 1;
                }
              }
            }
          }
          s0 = s1;
        }
      } else {
        std::vector<geom::Box> test_boxes(sub.size());
        std::vector<int> test_sign(sub.size(), 0);
        for (std::size_t ri = 0; ri < sub.size(); ++ri) {
          if (sub[ri].size() < 3) continue;
          for (const auto& p : sub[ri]) test_boxes[ri].add(p);
          test_sign[ri] = geom::area(sub[ri]) > 0 ? 1 : -1;
        }
        for (std::size_t s = 0; s < sp.size(); ++s) {
          const Point pt = sp[s].test;
          int winding = 0;
          bool on_b = false;
          for (std::size_t ri = 0; ri < sub.size(); ++ri) {
            if (test_sign[ri] == 0) continue;
            const auto& tb = test_boxes[ri];
            if (pt.x < tb.x0 || pt.x > tb.x1 || pt.y < tb.y0 || pt.y > tb.y1) continue;
            const int h = ring_hit(sub[ri], pt);
            if (h == 2) { on_b = true; break; }
            if (h == 1) winding += test_sign[ri];
          }
          if (on_b || winding > 0) sp_in_test[s] = 1;
        }
      }
      std::vector<geom::Box> sp_boxes(sp.size());
      for (std::size_t s = 0; s < sp.size(); ++s)
        for (const auto& p : sp[s].ring) sp_boxes[s].add(p);
      Rings keep;
      for (std::size_t s = 0; s < sp.size(); ++s) {
        bool ok = sp_in_test[s] != 0;
        for (std::size_t o = 0; !ok && o < sp.size(); ++o) {
          if (o == s) continue;
          const auto& ob = sp_boxes[o];
          const Point pt = sp[s].test;
          if (pt.x < ob.x0 || pt.x > ob.x1 || pt.y < ob.y0 || pt.y > ob.y1) continue;
          const auto& sb = sp_boxes[s];
          const Point po = sp[o].test;
          if (po.x < sb.x0 || po.x > sb.x1 || po.y < sb.y0 || po.y > sb.y1) continue;
          ok = ring_hit(sp[o].ring, pt) != 0 && ring_hit(sp[s].ring, po) != 0;
        }
        if (ok) keep.push_back(sp[s].ring);
      }
      if (!keep.empty()) {
        keep.insert(keep.begin(), fill.begin(), fill.end());
        fill = geom::unite(keep);
        fill = geom::subtract(fill, holes);
      } else {
        fill = std::move(sub);
      }
    } else {
      fill = geom::subtract(fill, holes);
    }
    // Minimum width: deflate, drop blobs narrower than min_thickness on both axes, re-inflate.
    if (prune) {
      const Coord d = half_min - kMinWidthEpsilon;
      Rings kept;
      for (auto& poly : geom::offset_polygons(fill, -d, geom::Corners::Chamfer, kMaxError)) {
        geom::Box ob;
        for (const auto& p : poly.outer) ob.add(p);
        if (std::max(ob.x1 - ob.x0, ob.y1 - ob.y0) < zone.min_thickness) continue;
        kept.push_back(std::move(poly.outer));
        append(kept, std::move(poly.holes));
      }
      fill = geom::offset(kept, d, geom::Corners::Round, kMaxError);
    }
    // Trim what re-inflating added outside the zone, into clearances, and into thermal pads' holes.
    for (const int i : thermal_pads)
      if (const auto hi = pad_hole_.find(i); hi != pad_hole_.end())
        append(holes, geom::shape_rings(cm_.holes[static_cast<std::size_t>(hi->second)].shape, 0, kMaxError));
    // Same-net zones of explicitly higher priority own their area (subtractHigherPriorityZones).
    Rings owned;
    for (std::size_t o = 0; o < b_.zones.size(); ++o) {
      const auto& other = b_.zones[o];
      if (static_cast<int>(o) == z || other.rule_area || other.teardrop || other.net != zone.net || !(other.copper & lb)) continue;
      if (other.priority > zone.priority) append(owned, outline_rings(other));
    }
    if (owned.empty() && !zone.hatched) return geom::subtract_polygons(geom::intersect(fill, extents), holes);
    fill = geom::subtract(geom::intersect(fill, extents), holes);
    if (!owned.empty()) fill = geom::subtract(fill, owned);
    // Hatched fills are not modelled. The stored hatch is kept only where the solid fill for the current copper
    // still is: copper the refill would knock out must not carry a connection (rule 6: be conservative). A
    // hatched zone stored without a fill gets none.
    if (zone.hatched) {
      Rings stored;
      for (const auto& [l, pts] : zone.fills)
        if (l == layer && pts.size() >= 3) stored.push_back(pts);
      fill = geom::intersect(fill, geom::unite(stored));
    }
    return geom::polygons(fill);
  }

  // Islands whose cluster holds no pad (CN_CLUSTER::IsOrphaned), removed per zone and layer by island_removal_mode,
  // unless every island of the zone on every layer is one (an unconnected pour is kept as drawn).
  int remove_islands(model::Board& out, const std::vector<std::uint8_t>& refilled) const {
    const CopperModel cm = build_copper(out);
    geom::Box all;
    for (const auto& it : cm.items) all.add(it.box);
    if (all.empty()) return 0;
    index::UniformGrid grid(all.inflated(1), 1'048'576, cm.items.size());
    for (std::size_t i = 0; i < cm.items.size(); ++i) grid.insert(static_cast<int>(i), cm.items[i].box);
    grid.freeze();
    const ZoneFills fills(cm);
    const Connectivity con = compute_connectivity(out, cm, grid, true, &fills);
    std::set<int> with_pad;
    for (std::size_t i = 0; i < cm.items.size(); ++i)
      if (cm.items[i].kind == ItemKind::Pad) with_pad.insert(con.root[i]);
    // Orphaned fill polygons per zone, and per (zone, layer) whether all of its polygons are.
    std::vector<std::vector<int>> orphan(out.zones.size());
    std::vector<std::vector<int>> count(out.zones.size(), std::vector<int>(static_cast<std::size_t>(out.copper_count()), 0));
    std::vector<std::vector<int>> orphans(out.zones.size(), std::vector<int>(static_cast<std::size_t>(out.copper_count()), 0));
    for (std::size_t i = 0; i < cm.items.size(); ++i) {
      const auto& it = cm.items[i];
      if (it.kind != ItemKind::Zone || !refilled[static_cast<std::size_t>(it.index)]) continue;
      const auto z = static_cast<std::size_t>(it.index);
      const auto l = static_cast<std::size_t>(out.zones[z].fills[static_cast<std::size_t>(it.sub)].first);
      ++count[z][l];
      if (!with_pad.count(con.root[i])) {
        orphan[z].push_back(it.sub);
        ++orphans[z][l];
      }
    }
    int removed = 0;
    for (std::size_t z = 0; z < out.zones.size(); ++z) {
      if (orphan[z].empty()) continue;
      bool all_isolated = true;
      for (std::size_t l = 0; l < count[z].size(); ++l)
        if (count[z][l] > 0 && orphans[z][l] != count[z][l]) all_isolated = false;
      if (all_isolated) continue;
      auto& zone = out.zones[z];
      if (zone.island_removal == 1) continue;
      std::vector<std::uint8_t> drop(zone.fills.size(), 0);
      for (const int k : orphan[z]) {
        const auto& pts = zone.fills[static_cast<std::size_t>(k)].second;
        if (zone.island_removal == 2 && std::abs(geom::area(pts)) >= zone.island_area_min) continue;
        drop[static_cast<std::size_t>(k)] = 1;
        ++removed;
      }
      std::vector<std::pair<int, std::vector<Point>>> kept;
      for (std::size_t k = 0; k < zone.fills.size(); ++k)
        if (!drop[k]) kept.push_back(std::move(zone.fills[k]));
      zone.fills = std::move(kept);
    }
    return removed;
  }

  const model::Board& b_;
  RuleEngine re_;
  CopperModel cm_;
  std::map<int, int> pad_item_, pad_hole_;  // pad index -> copper item / hole
  Rings board_;
  Coord worst_ = 0;
  std::vector<std::vector<std::vector<geom::Polygon>>> fills_;  // by zone, by layer
  std::vector<std::vector<Rings>> fractured_;  // fractured rings per (zone, layer)
  std::vector<std::string> warnings_;
};

}  // namespace

namespace {

// SHAPE_POLY_SET::Contains for a zone outline (outline plus holes): inside the outline, or within `accuracy` of its edge when
// accuracy > 1, and not inside a hole.
bool outline_contains(const model::Zone& z, Point p, Coord accuracy) {
  const auto& outer = z.outline.front();
  bool in = geom::point_in_polygon(p, outer);
  if (!in && accuracy > 1)
    for (std::size_t i = 0; i < outer.size() && !in; ++i) in = geom::point_seg_closer(p, outer[i], outer[(i + 1) % outer.size()], accuracy + 1);
  if (!in) return false;
  for (std::size_t h = 1; h < z.outline.size(); ++h)
    if (z.outline[h].size() >= 3 && geom::point_in_polygon(p, z.outline[h])) return false;
  return true;
}

geom::Box outline_box(const model::Zone& z) {
  geom::Box bx;
  for (const auto& ring : z.outline)
    for (const auto& q : ring) bx.add(q);
  return bx;
}

// ZONE_FILLER::Fill decides, before filling, on which of their conditional layers vias and pads that remove unconnected copper
// join a zone (their zone layer overrides): where the highest-priority zone at the via's hole or the pad's centre has their net,
// and no pour keepout covers them. The board's (zone_layer_connections) are replaced by the result.
void zone_layer_overrides(model::Board& b) {
  const int nl = b.copper_count();
  auto board_zone = [](const model::Zone& z) { return z.footprint < 0 && !z.outline.empty() && z.outline.front().size() > 2; };
  auto in_keepout = [&](const geom::Box& bx, int l, Point p) {
    for (const auto& z : b.zones)
      if (z.rule_area && z.keepout_pour && board_zone(z) && (z.copper & model::layer_bit(l)) && outline_box(z).intersects(bx) &&
          outline_contains(z, p, 0))
        return true;
    return false;
  };
  // findHighestPriorityZone, with its tie rule: a zone replaces the one found when its priority is higher or it has the net.
  auto highest = [&](const geom::Box& bx, int l, model::NetId net, Point p, Coord accuracy) -> const model::Zone* {
    int best_priority = 0;
    const model::Zone* best = nullptr;
    for (const auto& z : b.zones) {
      if (z.rule_area || !board_zone(z) || z.priority < best_priority || !(z.copper & model::layer_bit(l))) continue;
      if (!outline_box(z).intersects(bx) || !outline_contains(z, p, accuracy)) continue;
      if (z.priority > best_priority || z.net == net) {
        best_priority = z.priority;
        best = &z;
      }
    }
    return best;
  };
  for (auto& v : b.vias) {
    if (v.unconnected == model::UnconnectedLayers::KeepAll) continue;
    v.zone_layers = 0;
    const model::LayerMask cond = conditional_layers(v);
    geom::Box bx;
    bx.add(v.pos - Point{v.size / 2, v.size / 2});
    bx.add(v.pos + Point{v.size / 2, v.size / 2});
    for (int l = 0; l < nl; ++l) {
      if (!(cond & model::layer_bit(l)) || in_keepout(bx, l, v.pos)) continue;
      const model::Zone* z = highest(bx, l, v.net, v.pos, v.drill / 2 + 1);
      if (z && z->net == v.net && (v.unconnected != model::UnconnectedLayers::StartEndOnly || l == v.layer_top || l == v.layer_bottom))
        v.zone_layers |= model::layer_bit(l);
    }
  }
  for (auto& p : b.pads) {
    if (p.type != model::PadType::ThruHole || p.unconnected == model::UnconnectedLayers::KeepAll) continue;
    p.zone_layers = 0;
    const model::LayerMask cond = conditional_layers(p, nl);
    geom::Box bx;
    for (const auto& sh : pad_shapes(p)) bx.add(sh.box);
    for (int l = 0; l < nl; ++l) {
      if (!(cond & model::layer_bit(l)) || in_keepout(bx, l, p.pos)) continue;
      const model::Zone* z = highest(bx, l, p.net, p.pos, 0);
      if (z && z->net == p.net) p.zone_layers |= model::layer_bit(l);
    }
  }
}

}  // namespace

RefillResult refill_zones(const model::Board& b, const model::DesignRules& r) {
  const bool conditional = std::any_of(b.vias.begin(), b.vias.end(), [](const model::Via& v) { return v.unconnected != model::UnconnectedLayers::KeepAll; }) ||
                           std::any_of(b.pads.begin(), b.pads.end(), [](const model::Pad& p) {
                             return p.type == model::PadType::ThruHole && p.unconnected != model::UnconnectedLayers::KeepAll;
                           });
  if (!conditional) return Filler(b, r).run();
  model::Board c = b;
  zone_layer_overrides(c);
  return Filler(c, r).run();
}

std::vector<geom::Ring> thermal_spokes(const model::Pad& pad, const model::Zone& zone) {
  std::vector<Spoke> sp;
  spokes(pad, zone, sp);
  std::vector<geom::Ring> out;
  for (auto& s : sp) out.push_back(std::move(s.ring));
  return out;
}

namespace {

// Points where two closed rings cross (SHAPE_LINE_CHAIN::Intersect with aExcludeColinearAndTouching): proper
// crossings only, each rounded to the nanometre; `near` limits the first ring's edges to those meeting that box.
// When `idx` is provided, only edges in `idx` overlapping `near` are scanned (exact same set of crossings).
std::vector<Point> crossings(const Ring& a, const Ring& b, const geom::Box& near, const geom::PolygonIndex* idx = nullptr) {
  std::vector<Point> out;
  auto test_edge = [&](std::size_t i) {
    const Point p = a[i], q = a[(i + 1) % a.size()];
    geom::Box eb;
    eb.add(p);
    eb.add(q);
    if (!eb.intersects(near)) return;
    for (std::size_t j = 0; j < b.size(); ++j) {
      const Point c = b[j], d = b[(j + 1) % b.size()];
      const auto o1 = geom::orient(p, q, c), o2 = geom::orient(p, q, d), o3 = geom::orient(c, d, p), o4 = geom::orient(c, d, q);
      if (o1 == 0 || o2 == 0 || o3 == 0 || o4 == 0 || (o1 > 0) == (o2 > 0) || (o3 > 0) == (o4 > 0)) continue;
      const long double t = static_cast<long double>(o3) / static_cast<long double>(o3 - o4);
      out.push_back({geom::kiround(static_cast<double>(p.x + t * (q.x - p.x))), geom::kiround(static_cast<double>(p.y + t * (q.y - p.y)))});
    }
  };
  if (idx) {
    std::vector<int> edges;
    idx->edges_in(near, edges);
    for (const int ei : edges) test_edge(static_cast<std::size_t>(ei));
  } else {
    for (std::size_t i = 0; i < a.size(); ++i) test_edge(i);
  }
  return out;
}

}  // namespace

std::vector<StarvedThermal> starved_thermals(const model::Board& b, const model::DesignRules& r) {
  std::vector<StarvedThermal> out;
  const int min_spokes = r.minimums.min_resolved_spokes;  // the board setup's MIN_RESOLVED_SPOKES (custom rules are not read)
  if (const auto sev = r.severities.find("starved_thermal"); min_spokes <= 0 || (sev != r.severities.end() && sev->second == "ignore")) return out;
  const CopperModel cm = build_copper(b);
  geom::Box all;
  for (const auto& it : cm.items) all.add(it.box);
  if (all.empty()) return out;
  // zones_touching only inspects ItemKind::Zone items, so indexing zones alone avoids scanning every track/pad.
  index::UniformGrid zgrid(all.inflated(1), 1'048'576, cm.items.size());
  for (std::size_t i = 0; i < cm.items.size(); ++i)
    if (cm.items[i].kind == ItemKind::Zone) zgrid.insert(static_cast<int>(i), cm.items[i].box);
  zgrid.freeze();
  const ZoneFills zf(cm);
  // Items each fill polygon touches directly (CN_ZONE_LAYER::HasSingleConnection counts its graph neighbours): items of
  // its net, and items of any net that can change net; other zones' fills of the net that overlap it.
  std::vector<int> touching(cm.items.size(), 0);
  std::map<std::pair<int, int>, int> fill_item;  // (zone, fill index) -> copper item
  for (std::size_t i = 0; i < cm.items.size(); ++i) {
    const auto& it = cm.items[i];
    if (it.kind == ItemKind::Zone) fill_item[{it.index, it.sub}] = static_cast<int>(i);
    if (it.kind != ItemKind::Zone && !in_item_graph(it)) continue;
    std::set<int> hit;
    for (const auto& s : it.shapes)
      for (const int z : zones_touching(cm, zf, zgrid, s, it.layers, 1))  // touching counts, as SHAPE::Collide at 0
        if (z != static_cast<int>(i) && (cm.items[static_cast<std::size_t>(z)].net == it.net || (it.kind != ItemKind::Zone && can_change_net(it)))) hit.insert(z);
    for (const int z : hit) ++touching[static_cast<std::size_t>(z)];
  }
  // Pre-group zones and tracks by net, and cache fill bounding boxes, so each pad checks only nearby same-net fills/tracks.
  std::vector<std::vector<std::size_t>> zones_by_net(b.nets.size());
  for (std::size_t zi = 0; zi < b.zones.size(); ++zi) {
    const auto& z = b.zones[zi];
    if (!z.rule_area && !z.teardrop && z.net > 0 && !z.fills.empty() && static_cast<std::size_t>(z.net) < zones_by_net.size())
      zones_by_net[static_cast<std::size_t>(z.net)].push_back(zi);
  }
  std::vector<std::vector<std::size_t>> tracks_by_net(b.nets.size());
  std::vector<geom::Box> track_boxes(b.tracks.size());
  for (std::size_t ti = 0; ti < b.tracks.size(); ++ti) {
    const auto& t = b.tracks[ti];
    track_boxes[ti] = geom::Shape::segment(t.a, t.b, t.width / 2).box;
    if (t.net > 0 && static_cast<std::size_t>(t.net) < tracks_by_net.size())
      tracks_by_net[static_cast<std::size_t>(t.net)].push_back(ti);
  }
  for (std::size_t pi = 0; pi < b.pads.size(); ++pi) {
    const auto& pad = b.pads[pi];
    if (pad.net <= 0 || static_cast<std::size_t>(pad.net) >= zones_by_net.size() || zones_by_net[static_cast<std::size_t>(pad.net)].empty()) continue;
    const auto pad_copper = pad_shapes(pad);
    geom::Box pad_box;
    for (const auto& ps : pad_copper) pad_box.add(ps.box);
    for (const std::size_t zi : zones_by_net[static_cast<std::size_t>(pad.net)]) {
      const auto& zone = b.zones[zi];
      if (zone_connection(b, pad, zone) != ZoneConnect::Thermal) continue;
      const Coord tgap = thermal_gap(pad, zone);
      const geom::Box pad_near = pad_box.inflated(tgap / 2 + 100'000);
      for (int layer = 0; layer < b.copper_count(); ++layer) {
        const model::LayerMask lb = model::layer_bit(layer);
        if (!(pad.copper & lb) || !(zone.copper & lb)) continue;
        // Skip Clipper2 offset/unite when no fill of this zone on this layer overlaps the pad's thermal box.
        bool any_near = false;
        for (std::size_t k = 0; k < zone.fills.size(); ++k) {
          if (zone.fills[k].first != layer || zone.fills[k].second.size() < 3) continue;
          const auto f = fill_item.find({static_cast<int>(zi), static_cast<int>(k)});
          if (f == fill_item.end() || cm.items[static_cast<std::size_t>(f->second)].box.intersects(pad_near)) {
            any_near = true;
            break;
          }
        }
        if (!any_near) continue;
        // The pad grown by half its thermal gap: every spoke crosses this outline twice.
        const Rings grown = geom::unite(shapes_rings(pad_copper, tgap / 2));
        if (grown.empty()) continue;
        const Ring& outline = grown.front();
        const geom::Box near = rings_box({outline});
        int spokes_ok = 0, island = 0;
        for (std::size_t k = 0; k < zone.fills.size(); ++k) {
          const auto& [l, pts] = zone.fills[k];
          if (l != layer || pts.size() < 3) continue;
          const auto f = fill_item.find({static_cast<int>(zi), static_cast<int>(k)});
          const geom::PolygonIndex* pidx = nullptr;
          if (f != fill_item.end()) {
            const auto fi = static_cast<std::size_t>(f->second);
            if (!cm.items[fi].box.intersects(near)) continue;
            if (fi < zf.slot.size() && zf.slot[fi] >= 0) pidx = &zf.index[static_cast<std::size_t>(zf.slot[fi])];
          }
          auto xs = crossings(pts, outline, near, pidx);
          std::sort(xs.begin(), xs.end(), [](Point a, Point c) { return std::pair(a.x, a.y) < std::pair(c.x, c.y); });
          xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
          if (xs.size() < 2) continue;
          const bool single = f != fill_item.end() && touching[static_cast<std::size_t>(f->second)] == 1;
          (single ? island : spokes_ok) += static_cast<int>(xs.size() / 2);
        }
        if (spokes_ok == 0 && island == 0) continue;  // not connected at all: the connectivity check's business
        if (spokes_ok < min_spokes) {
          // Tracks of the net from inside the outline into the fill are spokes too. KiCad takes every track connected
          // to the pad, on any layer, and tests only its far end against this layer's fill.
          const geom::Box pbox1 = pad_box.inflated(1);
          for (const std::size_t ti : tracks_by_net[static_cast<std::size_t>(pad.net)]) {
            if (!track_boxes[ti].intersects(pbox1)) continue;
            const auto& t = b.tracks[ti];
            if (!(pad.copper & model::layer_bit(t.layer))) continue;
            const auto seg = geom::Shape::segment(t.a, t.b, t.width / 2);
            if (std::none_of(pad_copper.begin(), pad_copper.end(), [&](const geom::Shape& ps) { return geom::closer_than(seg, ps, 1); })) continue;
            const bool a_in = geom::point_in_polygon(t.a, outline), b_in = geom::point_in_polygon(t.b, outline);
            if (a_in == b_in) continue;
            const Point other = a_in ? t.b : t.a;
            for (const auto& [l, pts] : zone.fills)
              if (l == layer && geom::point_in_polygon(other, pts)) {
                ++spokes_ok;
                break;
              }
          }
        }
        if (spokes_ok == 0) std::swap(spokes_ok, island);  // only islands: left to the connectivity check
        if (spokes_ok < min_spokes) out.push_back({static_cast<int>(pi), static_cast<int>(zi), layer, spokes_ok, island});
      }
    }
  }
  return out;
}

}  // namespace tmk::drc
