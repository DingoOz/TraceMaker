// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/silk.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

#include "drc/copper.hpp"
#include "geom/shape.hpp"
#include "io/kicad/board_editor.hpp"

namespace tmk::passes {
namespace {

using geom::Box;
using geom::Shape;
using model::Point;
using sexpr::kNoNode;
using sexpr::NodeId;

// A silkscreen obstacle: its shape and the footprint it belongs to (-1: the board's). KiCad's silk_overlap includes a
// reference against its own footprint's graphics, so every obstacle counts.
struct Obstacle {
  Shape s;
  Box box;
  int footprint = -1;
  int text = -1;  // index into the text list when the obstacle is a text box (moved texts update it)
};

double norm90(double a) {
  a = std::fmod(a, 360.0);
  if (a < 0) a += 360.0;
  return a;
}

bool right_angle(double a) {
  const double r = std::fmod(norm90(a), 90.0);
  return r < 1e-6 || r > 90.0 - 1e-6;
}

Shape box_shape(const Box& b) { return Shape::polygon({{b.x0, b.y0}, {b.x1, b.y0}, {b.x1, b.y1}, {b.x0, b.y1}}, 0); }

// A text's box: centre `c`, along-text length `len`, height `h`, angle a multiple of 90 degrees.
Box text_box(Point c, Coord len, Coord h, double angle) {
  const bool turned = std::lround(norm90(angle) / 90.0) % 2 == 1;
  const Coord hx = (turned ? h : len) / 2, hy = (turned ? len : h) / 2;
  return Box{c.x - hx, c.y - hy, c.x + hx, c.y + hy};
}

struct Text {
  NodeId node = kNoNode;  // the property / fp_text / gr_text node
  int footprint = -1;
  bool reference = false;
  Point anchor;           // absolute
  double angle = 0;       // absolute (KiCad files store text angles absolute)
  Coord len = 0, h = 0;
  int jh = 0, jv = 0;     // justification: -1 left/top, 0 centre, 1 right/bottom
  // Centre of the text box for an anchor and angle (the justification moves the box off the anchor).
  Point centre(Point at, double a) const { return at + geom::rotate(Point{-jh * len / 2, -jv * h / 2}, a); }
  Point anchor_for(Point c, double a) const { return c - geom::rotate(Point{-jh * len / 2, -jv * h / 2}, a); }
  Box box() const { return text_box(centre(anchor, angle), len, h, angle); }
};

}  // namespace

SilkResult tidy_references(io::LoadedBoard& lb, const SilkOptions& opt) {
  SilkResult res;
  auto& doc = lb.doc;
  const model::Board& b = lb.board;
  const std::string silk = "F.SilkS";  // the back side is left alone (mirrored text frames)
  auto on_silk = [&](NodeId n) {
    const NodeId l = doc.find(n, "layer");
    return l != kNoNode && doc.str_at(l, 1) == silk;
  };
  auto xy = [&](NodeId n) -> std::optional<Point> {
    if (n == kNoNode) return std::nullopt;
    const auto x = doc.nm_at(n, 1), y = doc.nm_at(n, 2);
    if (!x || !y) return std::nullopt;
    return Point{*x, *y};
  };
  auto yes = [&](NodeId n, std::string_view key) {
    const NodeId k = doc.find(n, key);
    return k != kNoNode && (doc.children(k).size() < 2 || doc.str_at(k, 1) == "yes");
  };

  std::vector<Obstacle> obs;
  std::vector<Text> texts;
  // Graphics on the silkscreen (footprint graphics are stored in the footprint's frame, board graphics absolutely).
  auto add_graphic = [&](NodeId g, int fi, Point origin, double angle) {
    const bool local = fi >= 0;
    auto tf = [&](Point p) { return local ? origin + geom::rotate(p, angle) : p; };
    Coord w = 0;
    if (const NodeId s = doc.find(g, "stroke"); s != kNoNode)
      if (const NodeId wn = doc.find(s, "width"); wn != kNoNode) w = doc.nm_at(wn, 1).value_or(0);
    if (const NodeId wn = doc.find(g, "width"); wn != kNoNode && w == 0) w = doc.nm_at(wn, 1).value_or(0);
    const std::string_view h = doc.head(g).substr(3);
    std::vector<std::pair<Point, Point>> segs;
    const auto s = xy(doc.find(g, "start")), e = xy(doc.find(g, "end"));
    if (h == "line" && s && e) {
      segs.push_back({tf(*s), tf(*e)});
    } else if (h == "rect" && s && e) {
      const Point c[4] = {tf(*s), tf({e->x, s->y}), tf(*e), tf({s->x, e->y})};
      for (int k = 0; k < 4; ++k) segs.push_back({c[k], c[(k + 1) % 4]});
    } else if (h == "arc" && s && e) {
      const auto m = xy(doc.find(g, "mid"));
      if (m) segs.push_back({tf(*s), tf(*m)}), segs.push_back({tf(*m), tf(*e)});
      else segs.push_back({tf(*s), tf(*e)});
    } else if (h == "circle") {
      const auto c = xy(doc.find(g, "center"));
      if (c && e) {
        const double r = std::hypot(static_cast<double>(e->x - c->x), static_cast<double>(e->y - c->y));
        Point prev{};
        for (int k = 0; k <= 16; ++k) {
          const double t = 2 * std::numbers::pi * k / 16;
          const Point q = tf({c->x + static_cast<Coord>(r * std::cos(t)), c->y + static_cast<Coord>(r * std::sin(t))});
          if (k > 0) segs.push_back({prev, q});
          prev = q;
        }
      }
    } else if (h == "poly") {
      std::vector<Point> pts;
      if (const NodeId p = doc.find(g, "pts"); p != kNoNode)
        for (NodeId c : doc.children(p))
          if (doc.is_list(c) && doc.head(c) == "xy")
            if (const auto q = xy(c)) pts.push_back(tf(*q));
      for (std::size_t k = 0; k + 1 < pts.size(); ++k) segs.push_back({pts[k], pts[k + 1]});
      if (pts.size() > 2) segs.push_back({pts.back(), pts.front()});
      if (pts.size() > 2 && yes(g, "fill")) {
        Obstacle o{Shape::polygon(pts, 0), {}, fi, -1};
        for (const Point q : pts) o.box.add(q);
        obs.push_back(std::move(o));
      }
    }
    for (const auto& [a, c] : segs) {
      Obstacle o{Shape::segment(a, c, std::max<Coord>(w / 2, 1)), {}, fi, -1};
      o.box.add(a);
      o.box.add(c);
      o.box = o.box.inflated(w / 2 + 1);
      obs.push_back(std::move(o));
    }
  };
  auto add_text = [&](NodeId t, int fi, Point origin, double fp_angle, bool reference) {
    if (!on_silk(t) || yes(t, "hide")) return;
    const NodeId e = doc.find(t, "effects");
    if (e != kNoNode && yes(e, "hide")) return;
    Text tx;
    tx.node = t;
    tx.footprint = fi;
    tx.reference = reference;
    const NodeId at = doc.find(t, "at");
    const Point p = xy(at).value_or(Point{});
    tx.anchor = fi >= 0 ? origin + geom::rotate(p, fp_angle) : p;
    tx.angle = at != kNoNode ? doc.number_at(at, 3).value_or(0.0) : 0.0;
    Coord w = 1'000'000, h = 1'000'000, th = 150'000;
    if (e != kNoNode)
      if (const NodeId f = doc.find(e, "font"); f != kNoNode) {
        if (const NodeId s = doc.find(f, "size"); s != kNoNode) {
          h = doc.nm_at(s, 1).value_or(h);
          w = doc.nm_at(s, 2).value_or(h);
        }
        if (const NodeId tn = doc.find(f, "thickness"); tn != kNoNode) th = doc.nm_at(tn, 1).value_or(th);
      }
    if (e != kNoNode)
      if (const NodeId j = doc.find(e, "justify"); j != kNoNode)
        for (NodeId c : doc.children(j)) {
          if (doc.is_list(c)) continue;
          const std::string v = doc.str(c);
          if (v == "left") tx.jh = -1;
          if (v == "right") tx.jh = 1;
          if (v == "top") tx.jv = -1;
          if (v == "bottom") tx.jv = 1;
        }
    const std::string s = doc.head(t) == "property" ? doc.str_at(t, 2) : doc.head(t) == "fp_text" ? doc.str_at(t, 2) : doc.str_at(t, 1);
    tx.len = static_cast<Coord>(static_cast<double>(s.size()) * static_cast<double>(w) * opt.advance) + th;
    tx.h = static_cast<Coord>(static_cast<double>(h) * opt.height) + th;
    texts.push_back(tx);
  };

  for (NodeId c : doc.children(doc.root())) {
    if (!doc.is_list(c)) continue;
    const std::string_view h = doc.head(c);
    if (h.starts_with("gr_") && h != "gr_text" && h != "gr_text_box" && on_silk(c)) add_graphic(c, -1, {}, 0);
    else if (h == "gr_text") add_text(c, -1, {}, 0, false);
  }
  for (std::size_t fi = 0; fi < b.footprints.size(); ++fi) {
    const auto& fp = b.footprints[fi];
    if (fp.node == kNoNode) continue;
    for (NodeId c : doc.children(fp.node)) {
      if (!doc.is_list(c)) continue;
      const std::string_view h = doc.head(c);
      if (h.starts_with("fp_") && h != "fp_text" && h != "fp_text_box" && on_silk(c)) add_graphic(c, static_cast<int>(fi), fp.pos, fp.angle);
      else if (h == "fp_text") add_text(c, static_cast<int>(fi), fp.pos, fp.angle, doc.str_at(c, 1) == "reference");
      else if (h == "property") add_text(c, static_cast<int>(fi), fp.pos, fp.angle, doc.str_at(c, 1) == "Reference");
    }
  }
  // Exposed copper on the front: every pad with copper on the top layer (its mask opening is about its copper).
  std::vector<Obstacle> pads;
  for (const auto& p : b.pads) {
    if (!(p.copper & model::layer_bit(0))) continue;
    for (auto& s : drc::pad_shapes(p)) {
      Obstacle o{s, s.box, p.footprint, -1};
      pads.push_back(std::move(o));
    }
  }
  const Box edge = b.edge_bbox();
  // Each footprint's body: its courtyard (or its pads) as a box.
  std::vector<Box> body(b.footprints.size());
  for (const auto& g : b.graphics)
    if (g.footprint >= 0 && g.layer == "F.CrtYd") {
      body[static_cast<std::size_t>(g.footprint)].add(g.a);
      body[static_cast<std::size_t>(g.footprint)].add(g.b);
      for (const Point q : g.pts) body[static_cast<std::size_t>(g.footprint)].add(q);
    }
  for (const auto& p : b.pads)
    if (p.footprint >= 0 && body[static_cast<std::size_t>(p.footprint)].empty())
      for (const auto& s : drc::pad_shapes(p)) body[static_cast<std::size_t>(p.footprint)].add(s.box);

  auto clear = [&](std::size_t ti, const Box& bx) {
    if (!edge.empty() && (bx.x0 < edge.x0 + 2 * opt.margin || bx.y0 < edge.y0 + 2 * opt.margin || bx.x1 > edge.x1 - 2 * opt.margin ||
                          bx.y1 > edge.y1 - 2 * opt.margin))
      return false;
    const Shape sh = box_shape(bx);
    const Box near = bx.inflated(opt.margin + 1);
    for (const auto& o : pads)
      if (o.box.intersects(near) && geom::closer_than(sh, o.s, opt.margin)) return false;
    for (const auto& o : obs)
      if (o.box.intersects(near) && geom::closer_than(sh, o.s, opt.margin)) return false;  // its own footprint's silkscreen too (KiCad checks it)
    for (std::size_t k = 0; k < texts.size(); ++k)
      if (k != ti && texts[k].box().intersects(near)) return false;
    return true;
  };

  // References in order: larger bodies first (they have the fewest places), then by reference.
  std::vector<std::size_t> order;
  for (std::size_t i = 0; i < texts.size(); ++i)
    if (texts[i].reference && texts[i].footprint >= 0) order.push_back(i);
  auto area = [&](std::size_t i) {
    const Box& bb = body[static_cast<std::size_t>(texts[i].footprint)];
    return bb.empty() ? 0.0 : static_cast<double>(bb.x1 - bb.x0) * static_cast<double>(bb.y1 - bb.y0);
  };
  std::stable_sort(order.begin(), order.end(), [&](std::size_t x, std::size_t y) {
    if (area(x) != area(y)) return area(x) > area(y);
    return b.footprints[static_cast<std::size_t>(texts[x].footprint)].reference < b.footprints[static_cast<std::size_t>(texts[y].footprint)].reference;
  });
  for (const std::size_t ti : order) {
    Text& t = texts[ti];
    const auto& fp = b.footprints[static_cast<std::size_t>(t.footprint)];
    if (fp.back) continue;
    ++res.checked;
    if (!right_angle(t.angle) || !right_angle(fp.angle)) {
      ++res.skipped;
      continue;
    }
    if (clear(ti, t.box())) {
      ++res.clear;
      continue;
    }
    // Candidates: on the body, beside it (above, below, right, left), at its corners, the same turned by 90 degrees,
    // then a wider ring. The first that is clear wins (deterministic order).
    const Box& bb = body[static_cast<std::size_t>(t.footprint)].empty() ? Box{fp.pos.x, fp.pos.y, fp.pos.x, fp.pos.y}
                                                                        : body[static_cast<std::size_t>(t.footprint)];
    const Point mid{(bb.x0 + bb.x1) / 2, (bb.y0 + bb.y1) / 2};
    const double a0 = std::lround(norm90(t.angle) / 90.0) % 2 == 0 ? 0.0 : 90.0;
    const double a1 = a0 == 0.0 ? 90.0 : 0.0;
    std::optional<std::pair<Point, double>> found;
    for (int ring = 0; ring < 3 && !found; ++ring) {
      const Coord gap = opt.gap + ring * 3 * opt.gap;
      for (const double a : {a0, a1}) {
        const Box probe = text_box({0, 0}, t.len, t.h, a);
        const Coord hx = (probe.x1 - probe.x0) / 2, hy = (probe.y1 - probe.y0) / 2;
        std::vector<Point> cand;
        if (ring == 0) cand.push_back(mid);
        cand.push_back({mid.x, bb.y0 - gap - hy});
        cand.push_back({mid.x, bb.y1 + gap + hy});
        cand.push_back({bb.x1 + gap + hx, mid.y});
        cand.push_back({bb.x0 - gap - hx, mid.y});
        cand.push_back({bb.x1 + gap + hx, bb.y0 - gap - hy});
        cand.push_back({bb.x0 - gap - hx, bb.y0 - gap - hy});
        cand.push_back({bb.x1 + gap + hx, bb.y1 + gap + hy});
        cand.push_back({bb.x0 - gap - hx, bb.y1 + gap + hy});
        for (const Point c : cand) {
          const Point q{c.x - c.x % 10'000, c.y - c.y % 10'000};  // 0.01 mm
          if (clear(ti, text_box(q, t.len, t.h, a))) {
            found = {{q, a}};
            break;
          }
        }
        if (found) break;
      }
    }
    if (found) {
      const auto [c, a] = *found;
      t.angle = a;
      t.anchor = t.anchor_for(c, a);
      const Point local = geom::rotate(t.anchor - fp.pos, -fp.angle);
      const NodeId at = doc.find(t.node, "at");
      std::string txt = "(at " + sexpr::format_mm(local.x) + " " + sexpr::format_mm(local.y) + (a == 0.0 ? "" : " " + io::format_angle(a));
      if (at != kNoNode) {
        for (std::size_t i = 4; i < doc.children(at).size(); ++i) txt += " " + std::string(doc.raw(doc.child(at, i)));
        doc.replace(at, txt + ")");
      } else {
        doc.append_child(t.node, txt + ")");
      }
      ++res.moved;
      res.changes.push_back({fp.reference, "moved", static_cast<double>(c.x) / 1e6, static_cast<double>(c.y) / 1e6, a});
    } else if (opt.hide_when_stuck) {
      // KiCad 8+: (hide yes) on the property; older files: the flag inside (effects).
      if (doc.head(t.node) == "property") doc.append_child(t.node, "(hide yes)");
      else if (const NodeId e = doc.find(t.node, "effects"); e != kNoNode) doc.append_child(e, "hide");
      t.len = t.h = 0;
      t.anchor = Point{INT64_MIN / 4, INT64_MIN / 4};  // off every box
      ++res.hidden;
      res.changes.push_back({fp.reference, "hidden", 0, 0, 0});
    } else {
      ++res.stuck;
      res.changes.push_back({fp.reference, "stuck", 0, 0, 0});
    }
  }
  return res;
}

}  // namespace tmk::passes
