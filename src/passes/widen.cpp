// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/widen.hpp"

#include <algorithm>
#include <cmath>

#include "route/obstacles.hpp"

namespace tmk::passes {
namespace {

using model::NetId;
using model::Point;

Coord length_of(const model::Track& t) {
  return static_cast<Coord>(std::llround(std::hypot(static_cast<double>(t.b.x - t.a.x), static_cast<double>(t.b.y - t.a.y))));
}

}  // namespace

WidenResult widen_tracks(const model::Board& board, const model::DesignRules& rules, std::vector<model::Track>& tracks,
                         const std::vector<model::Via>& vias, const WidenOptions& opt) {
  WidenResult res;
  const std::size_t nets = board.nets.size();
  std::vector<Coord> class_width(nets, 0), target(nets, 0);
  std::vector<std::string> source(nets);
  std::vector<std::uint8_t> skip(nets, 0);
  for (std::size_t n = 1; n < nets; ++n) class_width[n] = std::max(rules.class_for(board.nets[n].name).track_width, rules.minimums.track_width);
  for (const NetId n : opt.skip_nets)
    if (n > 0 && static_cast<std::size_t>(n) < nets) skip[static_cast<std::size_t>(n)] = 1;

  // Neck-down max-length subdivision: split long necked-down segments at `opt.max_neck_length` from their ends so
  // the unobstructed interior body can widen back up to class width while the short escape leg stays necked.
  if (opt.max_neck_length > 0) {
    auto lerp_pt = [](Point a, Point b, double t) -> Point {
      return Point{a.x + static_cast<Coord>(std::llround(static_cast<double>(b.x - a.x) * t)),
                   a.y + static_cast<Coord>(std::llround(static_cast<double>(b.y - a.y) * t))};
    };
    std::vector<model::Track> split;
    split.reserve(tracks.size());
    for (const auto& t : tracks) {
      const auto n = static_cast<std::size_t>(t.net);
      const Coord len = length_of(t);
      if (t.locked || t.net <= 0 || n >= nets || skip[n] || t.width >= class_width[n] || len <= opt.max_neck_length) {
        split.push_back(t);
        continue;
      }
      const double L = static_cast<double>(len);
      const double d = static_cast<double>(opt.max_neck_length);
      if (len > 2 * opt.max_neck_length) {
        const Point m1 = lerp_pt(t.a, t.b, d / L);
        const Point m2 = lerp_pt(t.a, t.b, (L - d) / L);
        model::Track s1 = t, s2 = t, s3 = t;
        s1.b = m1;
        s2.a = m1;
        s2.b = m2;
        s3.a = m2;
        split.push_back(s1);
        split.push_back(s2);
        split.push_back(s3);
        ++res.neck_splits;
      } else {
        const Point m = lerp_pt(t.a, t.b, d / L);
        model::Track s1 = t, s2 = t;
        s1.b = m;
        s2.a = m;
        split.push_back(s1);
        split.push_back(s2);
        ++res.neck_splits;
      }
    }
    tracks = std::move(split);
  }

  // The router's own obstacle model over the board plus the new copper (rule 1): a wider track is accepted only if
  // segment_state calls it free against everything, the copper routed in this run included.
  model::Board w = board;
  route::Obstacles obs(w, rules);
  obs.set_soft_zones(opt.soft_zones);
  std::vector<int> item(tracks.size(), -1);  // copper item of each new track
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    w.tracks.push_back(tracks[i]);
    item[i] = obs.add_track(static_cast<int>(w.tracks.size()) - 1, static_cast<int>(i));
  }
  for (const auto& v : vias) {
    w.vias.push_back(v);
    obs.add_via(static_cast<int>(w.vias.size()) - 1, 0);
  }

  for (const auto& t : opt.targets) {
    const auto n = static_cast<std::size_t>(t.net);
    if (t.net <= 0 || n >= nets || skip[n] || t.width <= target[n]) continue;
    target[n] = t.width;
    source[n] = t.source;
  }
  // A stated target wins over the class width even when it is narrower: the user or the rule named that width.
  std::vector<std::uint8_t> explicit_target(nets, 0);
  for (std::size_t n = 1; n < nets; ++n) {
    if (target[n] > 0) explicit_target[n] = 1;
    else if (opt.restore_necked && !skip[n]) target[n] = class_width[n], source[n] = "net class";
  }

  // What a track end sits on. A track wider than the via or pad it ends on would stick out around it, so such a
  // track is widened to that size at most (doc 05 §39.1): the neck stays at the pin, as a designer would draw it.
  struct PadBox {
    std::vector<geom::Shape> shapes;
    geom::Box box;
    model::LayerMask copper = 0;
    Coord size = 0;
  };
  std::vector<std::vector<PadBox>> pads(nets);
  for (const auto& p : board.pads) {
    if (p.net <= 0 || p.copper == 0 || static_cast<std::size_t>(p.net) >= nets || target[static_cast<std::size_t>(p.net)] == 0) continue;
    PadBox pb{drc::pad_shapes(p), {}, p.copper, std::min(p.size_x, p.size_y)};
    for (const auto& s : pb.shapes) pb.box.add(s.box);
    pads[static_cast<std::size_t>(p.net)].push_back(std::move(pb));
  }
  auto end_limit = [&](const model::Track& t, Point e) {
    Coord lim = INT64_MAX;
    for (const auto& v : w.vias)
      if (v.net == t.net && v.pos == e && v.layer_top <= t.layer && t.layer <= v.layer_bottom) lim = std::min(lim, v.size);
    const geom::Shape probe = geom::Shape::point(e, 0);
    for (const auto& pb : pads[static_cast<std::size_t>(t.net)]) {
      if (!(pb.copper & model::layer_bit(t.layer)) || pb.box.empty() || e.x < pb.box.x0 || e.x > pb.box.x1 || e.y < pb.box.y0 || e.y > pb.box.y1) continue;
      for (const auto& s : pb.shapes)
        if (geom::closer_than(probe, s, 1)) {
          lim = std::min(lim, pb.size);
          break;
        }
    }
    return lim;
  };

  std::vector<int> report_of(nets, -1);
  auto report = [&](NetId n) -> WidenNet& {
    auto& slot = report_of[static_cast<std::size_t>(n)];
    if (slot < 0) {
      slot = static_cast<int>(res.nets.size());
      res.nets.push_back({});
      res.nets.back().net = n;
      res.nets.back().target = target[static_cast<std::size_t>(n)];
      res.nets.back().source = source[static_cast<std::size_t>(n)];
    }
    return res.nets[static_cast<std::size_t>(slot)];
  };

  // Nets with a stated target first (they are the ones that carry current), then restored neck-downs; within each
  // group in commit order. Each accepted width is entered in the model at once, so later checks see it.
  std::vector<std::size_t> order;
  for (int pass = 1; pass >= 0; --pass)
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      const auto n = static_cast<std::size_t>(tracks[i].net);
      if (tracks[i].net > 0 && n < nets && explicit_target[n] == pass) order.push_back(i);
    }
  const std::vector<model::Track> original = tracks;
  for (const std::size_t i : order) {
    auto& t = tracks[i];
    const auto n = static_cast<std::size_t>(t.net);
    if (t.locked || t.a == t.b || target[n] <= t.width) continue;
    auto& rn = report(t.net);
    ++rn.tracks;
    Coord goal = std::min({target[n], end_limit(t, t.a), end_limit(t, t.b)});
    {
      // A custom or board rule that caps the width holds for the widened track too.
      drc::CopperItem probe;
      probe.kind = drc::ItemKind::Track;
      probe.net = t.net;
      probe.layers = model::layer_bit(t.layer);
      probe.shapes = {geom::Shape::segment(t.a, t.b, t.width / 2)};
      probe.box = probe.shapes[0].box;
      probe.pos = t.a;
      probe.width = t.width;
      const Coord mx = obs.rules().track_width(probe, t.layer).second;
      if (mx > 0) goal = std::min(goal, mx);
    }
    if (goal <= t.width) {
      rn.at_target += goal < target[n];  // held by its pad or via: as wide as it may get
      continue;
    }
    if (res.out_of_work) continue;
    Coord got = 0;
    Coord last = 0;
    for (int k = opt.steps; k >= 1 && got == 0; --k) {
      Coord c = t.width + (goal - t.width) * k / std::max(1, opt.steps);
      if (k < opt.steps) c -= c % 1'000;
      if (c <= t.width || c == last) continue;
      last = c;
      if (res.checks >= opt.work_limit) {
        res.out_of_work = true;
        break;
      }
      ++res.checks;
      if (obs.segment_state(t.a, t.b, t.layer, c, t.net, false) == 0) got = c;
    }
    if (got == 0) continue;
    t.width = got;
    obs.remove_item(item[i]);
    w.tracks.push_back(t);
    item[i] = obs.add_track(static_cast<int>(w.tracks.size()) - 1, static_cast<int>(i));
    ++rn.widened;
    ++res.widened;
    rn.at_target += got == goal;
    rn.widened_length += length_of(t);
  }
  // Lengths per width, before and after, for every net the pass looked at.
  for (std::size_t i = 0; i < tracks.size(); ++i) {
    const auto n = static_cast<std::size_t>(tracks[i].net);
    if (tracks[i].net <= 0 || n >= nets || report_of[n] < 0) continue;
    auto& rn = res.nets[static_cast<std::size_t>(report_of[n])];
    rn.before[original[i].width] += length_of(original[i]);
    rn.after[tracks[i].width] += length_of(tracks[i]);
  }
  std::sort(res.nets.begin(), res.nets.end(), [](const WidenNet& a, const WidenNet& b) { return a.net < b.net; });

  // Audit contiguous runs of still-necked tracks against `opt.max_neck_length`.
  if (opt.max_neck_length > 0) {
    std::vector<std::vector<std::size_t>> necked_by_net(nets);
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      const auto n = static_cast<std::size_t>(tracks[i].net);
      if (tracks[i].net > 0 && n < nets && !skip[n] && tracks[i].width < class_width[n])
        necked_by_net[n].push_back(i);
    }
    for (std::size_t n = 1; n < nets; ++n) {
      const auto& idxs = necked_by_net[n];
      if (idxs.empty()) continue;
      const std::size_t k = idxs.size();
      std::vector<std::uint8_t> vis(k, 0);
      auto touches = [&](const model::Track& u, const model::Track& v) {
        if (u.layer != v.layer) return false;
        return u.a == v.a || u.a == v.b || u.b == v.a || u.b == v.b;
      };
      for (std::size_t s = 0; s < k; ++s) {
        if (vis[s]) continue;
        vis[s] = 1;
        std::vector<std::size_t> q = {s};
        Coord run_len = 0;
        int run_tracks = 0;
        while (!q.empty()) {
          const std::size_t cur = q.back();
          q.pop_back();
          const auto& tc = tracks[idxs[cur]];
          run_len += length_of(tc);
          ++run_tracks;
          for (std::size_t j = 0; j < k; ++j) {
            if (!vis[j] && touches(tc, tracks[idxs[j]])) {
              vis[j] = 1;
              q.push_back(j);
            }
          }
        }
        if (run_len > opt.max_neck_length) {
          res.neck_violations.push_back(NeckViolation{static_cast<NetId>(n), run_len, opt.max_neck_length, run_tracks});
        }
      }
    }
  }
  return res;
}

int neck_at_pads(const model::Board& board, std::vector<model::Track>& tracks, const std::vector<Coord>& floor_by_net) {
  struct PadEnd {
    std::vector<geom::Shape> shapes;
    geom::Box box;
    model::LayerMask copper = 0;
    Coord small = 0, large = 0;
  };
  std::vector<std::vector<PadEnd>> pads(board.nets.size());
  for (const auto& p : board.pads) {
    if (p.net <= 0 || p.copper == 0 || static_cast<std::size_t>(p.net) >= pads.size()) continue;
    PadEnd pe{drc::pad_shapes(p), {}, p.copper, std::min(p.size_x, p.size_y), std::max(p.size_x, p.size_y)};
    for (const auto& s : pe.shapes) pe.box.add(s.box);
    pads[static_cast<std::size_t>(p.net)].push_back(std::move(pe));
  }
  // The pad a track end sits in, if the track is wider than its smaller side.
  auto pad_at = [&](const model::Track& t, Point e) -> const PadEnd* {
    const geom::Shape probe = geom::Shape::point(e, 0);
    for (const auto& pe : pads[static_cast<std::size_t>(t.net)]) {
      if (!(pe.copper & model::layer_bit(t.layer)) || pe.box.empty() || e.x < pe.box.x0 || e.x > pe.box.x1 || e.y < pe.box.y0 || e.y > pe.box.y1) continue;
      for (const auto& s : pe.shapes)
        if (geom::closer_than(probe, s, 1)) return &pe;
    }
    return nullptr;
  };
  int necks = 0;
  std::vector<model::Track> out;
  out.reserve(tracks.size());
  for (const auto& t0 : tracks) {
    if (t0.locked || t0.net <= 0 || static_cast<std::size_t>(t0.net) >= pads.size()) {
      out.push_back(t0);
      continue;
    }
    const Coord fl = static_cast<std::size_t>(t0.net) < floor_by_net.size() ? floor_by_net[static_cast<std::size_t>(t0.net)] : 0;
    // Pieces from a to b; the a end first, then the b end of the remaining piece.
    std::vector<model::Track> pieces{t0};
    for (const bool at_b : {false, true}) {
      model::Track& t = at_b ? pieces.back() : pieces.front();
      const Point e = at_b ? t.b : t.a, o = at_b ? t.a : t.b;
      const PadEnd* pe = pad_at(t, e);
      if (pe == nullptr) continue;
      const Coord nw = std::max(std::min(t.width, pe->small), fl);
      if (nw >= t.width) continue;
      const Coord dx = o.x - e.x, dy = o.y - e.y;
      const Coord adx = dx < 0 ? -dx : dx, ady = dy < 0 ? -dy : dy;
      if (!(dx == 0 || dy == 0 || adx == ady)) continue;  // off-angle: left as it is (an exact split point may not exist)
      const Coord steps = std::max(adx, ady);              // length along the major axis
      if (steps == 0) continue;
      const Coord want = pe->large / 2 + 200'000;           // along the track
      // On a diagonal a step of 1 in x and y is sqrt(2) long.
      const Coord k = adx == ady ? static_cast<Coord>(static_cast<double>(want) / std::sqrt(2.0)) : want;
      if (k >= steps) {
        t.width = nw;  // the whole track is the neck
        ++necks;
        continue;
      }
      const Point m{e.x + (dx == 0 ? 0 : (dx > 0 ? k : -k)), e.y + (dy == 0 ? 0 : (dy > 0 ? k : -k))};
      model::Track neck = t, rest = t;
      if (at_b) {
        rest.b = m;
        neck.a = m;
        neck.width = nw;
        pieces.back() = rest;
        pieces.push_back(neck);
      } else {
        neck.b = m;
        neck.width = nw;
        rest.a = m;
        pieces.front() = rest;
        pieces.insert(pieces.begin(), neck);
      }
      ++necks;
    }
    out.insert(out.end(), pieces.begin(), pieces.end());
  }
  tracks = std::move(out);
  return necks;
}

}  // namespace tmk::passes
