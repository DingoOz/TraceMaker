// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/thermal_lanes.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "drc/copper.hpp"
#include "drc/refill.hpp"
#include "geom/clip.hpp"

namespace tmk::passes {

ThermalLanes thermal_lanes(const model::Board& board, const model::DesignRules& rules) {
  ThermalLanes out;
  const Coord clearance = std::max(rules.minimums.clearance, rules.classes.empty() ? Coord{0} : rules.default_class().clearance);
  out.per_pad = std::max(1, rules.minimums.min_resolved_spokes);
  std::map<model::NetId, std::string> area_of;  // ordered: the rules come out in net order
  for (const auto& zone : board.zones) {
    if (zone.rule_area || zone.net <= 0 || zone.hatched || zone.outline.empty()) continue;
    const geom::Shape zpoly = geom::Shape::polygon(zone.outline.front(), 0);
    for (int layer = 0; layer < board.copper_count(); ++layer) {
      if (!(zone.copper & model::layer_bit(layer))) continue;
      for (const auto& pad : board.pads) {
        if (pad.net != zone.net || !(pad.copper & model::layer_bit(layer))) continue;
        const model::ZoneConnect c = pad.zone_connect != model::ZoneConnect::Inherited ? pad.zone_connect : zone.connect;
        const bool thermal = c == model::ZoneConnect::Thermal || (c == model::ZoneConnect::ThtThermal && pad.drill_x > 0);
        if (!thermal || !geom::closer_than(geom::Shape::point(pad.pos, 0), zpoly, 1)) continue;
        const geom::Box near = geom::Box{pad.pos.x, pad.pos.y, pad.pos.x, pad.pos.y}.inflated(10'000'000);
        geom::Rings others;
        for (const auto& p : board.pads)
          if (p.net != pad.net && (p.copper & model::layer_bit(layer)))
            for (const auto& sh : drc::pad_shapes(p))
              if (sh.box.intersects(near))
                for (auto& r : geom::shape_rings(sh, clearance, 5'000)) others.push_back(std::move(r));
        std::vector<std::pair<double, geom::Rings>> cand;  // (area left, corridor)
        for (auto& ring : drc::thermal_spokes(pad, zone)) {
          geom::Rings lane = geom::offset(geom::Rings{std::move(ring)}, zone.min_thickness + clearance, geom::Corners::Chamfer, 5'000);
          if (!others.empty()) lane = geom::subtract(lane, others);
          double a = 0;
          for (const auto& r : lane) a += std::abs(geom::area(r));
          cand.push_back({a, std::move(lane)});
        }
        std::stable_sort(cand.begin(), cand.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        if (cand.empty()) continue;
        ++out.pads;
        std::string& area = area_of[pad.net];
        if (area.empty()) area = "tm_thermal_lane_" + std::to_string(pad.net);
        for (std::size_t k = 0; k < cand.size() && static_cast<int>(k) < out.per_pad; ++k)
          for (auto& poly : geom::polygons(cand[k].second)) {
            model::Zone z;
            z.rule_area = true;
            z.name = area;
            z.copper = model::layer_bit(layer);
            z.layers = {board.copper_name(layer)};
            z.outline = {std::move(poly.outer)};
            out.zones.push_back(std::move(z));
            ++out.corridors;
          }
      }
    }
  }
  for (const auto& [net, area] : area_of) {
    const std::string& name = board.nets[static_cast<std::size_t>(net)].name;
    std::string q;
    for (char ch : name) q += ch == '\'' ? std::string("\\'") : std::string(1, ch);
    model::CustomRule r{"thermal lanes of " + name, "A.NetName != '" + q + "' && A.intersectsArea('" + area + "')", "", "error", {}};
    r.constraints.push_back({"disallow", std::nullopt, std::nullopt, std::nullopt, {"track", "via"}});
    out.rules.push_back(std::move(r));
  }
  return out;
}

}  // namespace tmk::passes
