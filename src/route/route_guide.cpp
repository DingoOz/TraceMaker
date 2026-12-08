// SPDX-License-Identifier: GPL-3.0-or-later
#include "route/route_guide.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include "core/parse_double.hpp"
#include "core/units.hpp"
#include "geom/shape.hpp"

namespace tmk::route {
namespace {

using geom::Point;
using model::Board;
using model::DesignRules;
using model::Graphic;
using model::LayerMask;
using model::NetId;

std::string trim(std::string_view s) {
  std::size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
  return std::string(s.substr(a, b - a));
}

std::string lower_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  return out;
}

double parse_double_strict(std::string_view s, const char* what) {
  const auto v = parse_double(s);
  if (!v) throw std::runtime_error(std::string("invalid ") + what + ": '" + std::string(s) + "'");
  return *v;
}

bool is_user_layer(std::string_view layer) {
  if (layer.rfind("User.", 0) == 0) return true;
  return layer == "Dwgs.User" || layer == "Cmts.User" || layer == "Eco1.User" || layer == "Eco2.User";
}

std::vector<std::string> split_char(std::string_view s, char delim) {
  std::vector<std::string> parts;
  std::size_t pos = 0;
  while (pos <= s.size()) {
    const std::size_t nxt = s.find(delim, pos);
    if (nxt == std::string_view::npos) {
      parts.push_back(std::string(s.substr(pos)));
      break;
    }
    parts.push_back(std::string(s.substr(pos, nxt - pos)));
    pos = nxt + 1;
  }
  return parts;
}

std::vector<NetId> resolve_pattern_nets(const Board& b, const DesignRules& rules, const std::vector<BusGroup>& buses,
                                        const std::string& pattern) {
  std::vector<NetId> out;
  const std::string lp = lower_ascii(pattern);
  if (lp.rfind("@class:", 0) == 0) {
    const std::string cls = pattern.substr(7);
    for (std::size_t n = 1; n < b.nets.size(); ++n) {
      if (rules.class_for(b.nets[n].name).name == cls) out.push_back(static_cast<NetId>(n));
    }
    return out;
  }
  if (lp.rfind("@bus:", 0) == 0) {
    const std::string bname = pattern.substr(5);
    for (const auto& bg : buses) {
      if (bg.name == bname) {
        out = bg.members;
        break;
      }
    }
    return out;
  }
  for (std::size_t n = 1; n < b.nets.size(); ++n) {
    if (bus_pattern_match(pattern, b.nets[n].name)) out.push_back(static_cast<NetId>(n));
  }
  return out;
}

// Parses optional `:key=val` / `:hard` / `:poly` modifiers into `g`. Returns whether `:poly` was seen.
bool parse_modifiers(const Board& b, const std::vector<std::string>& tokens, std::size_t start_idx, RouteGuide& g,
                     bool* explicit_width = nullptr) {
  bool is_poly = false;
  for (std::size_t i = start_idx; i < tokens.size(); ++i) {
    const std::string tok = trim(tokens[i]);
    if (tok.empty()) continue;
    const std::string lt = lower_ascii(tok);
    if (lt == "hard") {
      g.hard = true;
    } else if (lt == "soft") {
      g.hard = false;
    } else if (lt == "poly" || lt == "polygon") {
      is_poly = true;
    } else if (lt.rfind("width=", 0) == 0) {
      std::string v = tok.substr(6);
      if (v.size() >= 2 && lower_ascii(v.substr(v.size() - 2)) == "mm") v.resize(v.size() - 2);
      const double mm = parse_double_strict(v, "route guide width");
      if (mm <= 0) throw std::runtime_error("route guide width must be > 0");
      g.radius = mm_to_nm(mm * 0.5);
      if (explicit_width) *explicit_width = true;
    } else if (lt.rfind("pen=", 0) == 0 || lt.rfind("penalty=", 0) == 0) {
      const std::size_t eq = tok.find('=');
      const double p = parse_double_strict(tok.substr(eq + 1), "route guide penalty");
      if (p < 0) throw std::runtime_error("route guide penalty must be >= 0");
      g.penalty = p;
    } else if (lt.rfind("layer=", 0) == 0 || lt.rfind("layers=", 0) == 0) {
      const std::size_t eq = tok.find('=');
      for (const std::string& lname : split_char(tok.substr(eq + 1), ',')) {
        const int ci = b.copper_index(trim(lname));
        if (ci < 0) throw std::runtime_error("unknown copper layer in route guide: " + lname);
        g.layers |= model::layer_bit(ci);
      }
    }
  }
  return is_poly;
}

std::vector<Point> rect_polygon(Point a, Point b) {
  const Coord x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x);
  const Coord y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
  return {Point{x0, y0}, Point{x1, y0}, Point{x1, y1}, Point{x0, y1}};
}

long double dist_point_to_poly(Point p, const std::vector<Point>& poly) {
  if (poly.size() < 3) return 1e30L;
  if (geom::point_in_polygon(p, poly)) return 0.0L;
  long double best = 1e30L;
  for (std::size_t i = 0; i < poly.size(); ++i) {
    const Point a = poly[i], e = poly[(i + 1) % poly.size()];
    best = std::min(best, geom::point_seg_dist(p, a, e));
  }
  return best;
}

long double dist_point_to_graphic(Point p, const Graphic& gr) {
  switch (gr.kind) {
    case Graphic::Kind::Line: return geom::point_seg_dist(p, gr.a, gr.b);
    case Graphic::Kind::Arc:
      return std::min(geom::point_seg_dist(p, gr.a, gr.c), geom::point_seg_dist(p, gr.c, gr.b));
    case Graphic::Kind::Rect: return dist_point_to_poly(p, rect_polygon(gr.a, gr.b));
    case Graphic::Kind::Poly: return dist_point_to_poly(p, gr.pts);
    case Graphic::Kind::Circle: {
      const long double r = std::hypot(static_cast<long double>(gr.b.x - gr.a.x), static_cast<long double>(gr.b.y - gr.a.y));
      const long double d = std::hypot(static_cast<long double>(p.x - gr.a.x), static_cast<long double>(p.y - gr.a.y));
      return d <= r ? 0.0L : (d - r);
    }
    case Graphic::Kind::Curve: {
      long double best = 1e30L;
      for (std::size_t i = 1; i < gr.pts.size(); ++i) best = std::min(best, geom::point_seg_dist(p, gr.pts[i - 1], gr.pts[i]));
      return best;
    }
  }
  return 1e30L;
}

bool pts_close(Point a, Point b, Coord tol = 500'000) {
  return std::llabs(a.x - b.x) <= tol && std::llabs(a.y - b.y) <= tol;
}

// Extracts connected line/arc segments on `layer` starting from `seed_idx`.
void collect_connected_segments(const Board& b, int seed_idx, const std::string& layer,
                                std::vector<std::array<Point, 2>>& segs, Coord& max_stroke) {
  std::vector<std::uint8_t> vis(b.graphics.size(), 0);
  std::vector<int> queue = {seed_idx};
  vis[static_cast<std::size_t>(seed_idx)] = 1;

  auto endpoints_of = [](const Graphic& gr) -> std::pair<Point, Point> { return {gr.a, gr.b}; };

  while (!queue.empty()) {
    const int cur = queue.back();
    queue.pop_back();
    const auto& gr = b.graphics[static_cast<std::size_t>(cur)];
    max_stroke = std::max(max_stroke, gr.width);
    if (gr.kind == Graphic::Kind::Line) {
      segs.push_back({gr.a, gr.b});
    } else if (gr.kind == Graphic::Kind::Arc) {
      segs.push_back({gr.a, gr.c});
      segs.push_back({gr.c, gr.b});
    } else {
      continue;
    }
    const auto [ca, cb] = endpoints_of(gr);
    for (std::size_t i = 0; i < b.graphics.size(); ++i) {
      if (vis[i]) continue;
      const auto& o = b.graphics[i];
      if (o.footprint != -1 || o.layer != layer) continue;
      if (o.kind != Graphic::Kind::Line && o.kind != Graphic::Kind::Arc) continue;
      const auto [oa, ob] = endpoints_of(o);
      if (pts_close(ca, oa) || pts_close(ca, ob) || pts_close(cb, oa) || pts_close(cb, ob)) {
        vis[i] = 1;
        queue.push_back(static_cast<int>(i));
      }
    }
  }
}

}  // namespace

std::vector<RouteGuide> parse_board_route_guides(const Board& board, const DesignRules& rules,
                                                 const std::vector<BusGroup>& buses, std::vector<std::string>* notes) {
  std::vector<RouteGuide> out;
  for (const auto& txt : board.texts) {
    if (txt.footprint != -1 || !is_user_layer(txt.layer)) continue;
    const std::string t = trim(txt.text);
    if (t.size() < 7 || lower_ascii(t.substr(0, 6)) != "guide:") continue;

    const std::string body = t.substr(6);
    const auto tokens = split_char(body, ':');
    if (tokens.empty() || trim(tokens[0]).empty()) continue;

    // Handle `@class:NAME` or `@bus:NAME` where the selector itself contains one colon.
    std::string pattern = trim(tokens[0]);
    std::size_t mod_start = 1;
    const std::string lp = lower_ascii(pattern);
    if ((lp == "@class" || lp == "@bus") && tokens.size() >= 2) {
      pattern += ":" + trim(tokens[1]);
      mod_start = 2;
    }

    RouteGuide g;
    g.name = pattern;
    g.pattern = pattern;
    g.source = "board:" + txt.layer;
    bool explicit_width = false;
    try {
      parse_modifiers(board, tokens, mod_start, g, &explicit_width);
    } catch (const std::exception& e) {
      if (notes) notes->push_back("route guide '" + t + "' skipped: " + e.what());
      continue;
    }

    g.nets = resolve_pattern_nets(board, rules, buses, g.pattern);
    if (g.nets.empty()) {
      if (notes) notes->push_back("route guide '" + g.name + "' on " + txt.layer + " matched no nets");
      continue;
    }

    // Find the closest board-level graphic on the same user layer.
    int best_gr = -1;
    long double best_dist = 15'000'000.0L;  // 15 mm max association distance
    for (std::size_t i = 0; i < board.graphics.size(); ++i) {
      const auto& gr = board.graphics[i];
      if (gr.footprint != -1 || gr.layer != txt.layer) continue;
      const long double d = dist_point_to_graphic(txt.pos, gr);
      if (d < best_dist) {
        best_dist = d;
        best_gr = static_cast<int>(i);
      }
    }
    if (best_gr < 0) {
      if (notes) notes->push_back("route guide '" + g.name + "' on " + txt.layer + " has no nearby graphic");
      continue;
    }

    const auto& gr = board.graphics[static_cast<std::size_t>(best_gr)];
    if (gr.kind == Graphic::Kind::Rect) {
      g.polygons.push_back(rect_polygon(gr.a, gr.b));
    } else if (gr.kind == Graphic::Kind::Poly && gr.pts.size() >= 3) {
      g.polygons.push_back(gr.pts);
    } else if (gr.kind == Graphic::Kind::Line || gr.kind == Graphic::Kind::Arc) {
      Coord max_stroke = 0;
      collect_connected_segments(board, best_gr, txt.layer, g.segments, max_stroke);
      if (!explicit_width && max_stroke > 500'000) g.radius = max_stroke / 2;
    } else if (gr.kind == Graphic::Kind::Curve && gr.pts.size() >= 2) {
      for (std::size_t i = 1; i < gr.pts.size(); ++i) g.segments.push_back({gr.pts[i - 1], gr.pts[i]});
      if (!explicit_width && gr.width > 500'000) g.radius = gr.width / 2;
    } else {
      if (notes) notes->push_back("route guide '" + g.name + "' on " + txt.layer + " attached to unsupported graphic");
      continue;
    }

    if (!g.segments.empty() || !g.polygons.empty()) out.push_back(std::move(g));
  }
  return out;
}

RouteGuide parse_route_guide_spec(const Board& board, const DesignRules& rules, const std::vector<BusGroup>& buses,
                                  const std::string& spec) {
  const auto tokens = split_char(spec, ':');
  if (tokens.size() < 2)
    throw std::runtime_error("--route-guide expects PATTERN:x1,y1;x2,y2[:width=MM][:hard][:layer=L], got: " + spec);

  std::string pattern = trim(tokens[0]);
  std::size_t pts_idx = 1;
  const std::string lp = lower_ascii(pattern);
  if ((lp == "@class" || lp == "@bus") && tokens.size() >= 3) {
    pattern += ":" + trim(tokens[1]);
    pts_idx = 2;
  }
  if (pattern.empty() || pts_idx >= tokens.size())
    throw std::runtime_error("--route-guide missing pattern or coordinates: " + spec);

  std::vector<Point> pts;
  for (const std::string& pair : split_char(tokens[pts_idx], ';')) {
    const std::string pt = trim(pair);
    if (pt.empty()) continue;
    const auto xy = split_char(pt, ',');
    if (xy.size() != 2) throw std::runtime_error("--route-guide bad coordinate '" + pt + "' in: " + spec);
    const double x = parse_double_strict(trim(xy[0]), "route guide x");
    const double y = parse_double_strict(trim(xy[1]), "route guide y");
    pts.push_back(Point{mm_to_nm(x), mm_to_nm(y)});
  }
  if (pts.size() < 2) throw std::runtime_error("--route-guide needs at least 2 points: " + spec);

  RouteGuide g;
  g.name = pattern;
  g.pattern = pattern;
  g.source = "option";
  const bool force_poly = parse_modifiers(board, tokens, pts_idx + 1, g);
  g.nets = resolve_pattern_nets(board, rules, buses, g.pattern);

  const bool closed = pts.size() >= 4 && pts.front() == pts.back();
  if (force_poly || closed) {
    if (closed) pts.pop_back();
    if (pts.size() < 3) throw std::runtime_error("--route-guide polygon needs at least 3 distinct vertices: " + spec);
    g.polygons.push_back(std::move(pts));
  } else {
    for (std::size_t i = 1; i < pts.size(); ++i) g.segments.push_back({pts[i - 1], pts[i]});
  }
  return g;
}

}  // namespace tmk::route
