// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/gloss.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <tuple>
#include <utility>

#include "geom/shape.hpp"
#include "passes/octilinear.hpp"
#include "route/obstacles.hpp"

namespace tmk::passes {
namespace {

using geom::i128;
using model::NetId;
using model::Point;

using PtKey = std::pair<Coord, Coord>;
using LayerPtKey = std::tuple<NetId, int, Coord, Coord>;

PtKey pt_key(Point p) { return {p.x, p.y}; }

bool is_collinear(Point a, Point b, Point c) {
  const i128 ux = b.x - a.x, uy = b.y - a.y;
  const i128 vx = c.x - b.x, vy = c.y - b.y;
  if (ux * vy != uy * vx) return false;
  return ux * vx + uy * vy > 0;  // same direction, not folding back
}

bool acute_turn(Point in_vec, Point out_vec) {
  return static_cast<i128>(in_vec.x) * out_vec.x + static_cast<i128>(in_vec.y) * out_vec.y < 0;
}

bool same_axis(Point a, Point b, bool& horizontal) {
  if (a.y == b.y && a.x != b.x) {
    horizontal = true;
    return true;
  }
  if (a.x == b.x && a.y != b.y) {
    horizontal = false;
    return true;
  }
  return false;
}

struct LiveSet {
  model::Board w;
  route::Obstacles obs;
  std::vector<model::Track>& tracks;
  std::vector<model::Via>& vias;
  std::vector<bool> track_alive;
  std::vector<bool> via_alive;
  std::vector<int> track_item;
  std::vector<int> via_item;

  LiveSet(const model::Board& board, const model::DesignRules& rules, std::vector<model::Track>& tr, std::vector<model::Via>& vi,
          bool soft_zones)
      : w(board), obs(w, rules), tracks(tr), vias(vi), track_alive(tr.size(), true), via_alive(vi.size(), true),
        track_item(tr.size(), -1), via_item(vi.size(), -1) {
    obs.set_soft_zones(soft_zones);
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      w.tracks.push_back(tracks[i]);
      track_item[i] = obs.add_track(static_cast<int>(w.tracks.size()) - 1, static_cast<int>(i));
    }
    for (std::size_t i = 0; i < vias.size(); ++i) {
      w.vias.push_back(vias[i]);
      via_item[i] = obs.add_via(static_cast<int>(w.vias.size()) - 1, static_cast<int>(i));
    }
  }

  void hide_track(std::size_t i) {
    if (track_item[i] >= 0) {
      obs.remove_item(track_item[i]);
      track_item[i] = -1;
    }
  }
  void show_track(std::size_t i) {
    w.tracks.push_back(tracks[i]);
    track_item[i] = obs.add_track(static_cast<int>(w.tracks.size()) - 1, static_cast<int>(i));
  }
  void hide_via(std::size_t i) {
    if (via_item[i] >= 0) {
      obs.remove_item(via_item[i]);
      via_item[i] = -1;
    }
  }
  void show_via(std::size_t i) {
    w.vias.push_back(vias[i]);
    via_item[i] = obs.add_via(static_cast<int>(w.vias.size()) - 1, static_cast<int>(i));
  }

  void compact() {
    std::vector<model::Track> nt;
    nt.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i)
      if (track_alive[i]) nt.push_back(tracks[i]);
    tracks = std::move(nt);

    std::vector<model::Via> nv;
    nv.reserve(vias.size());
    for (std::size_t i = 0; i < vias.size(); ++i)
      if (via_alive[i]) nv.push_back(vias[i]);
    vias = std::move(nv);
  }
};

}  // namespace

GlossResult gloss_routes(const model::Board& board, const model::DesignRules& rules, std::vector<model::Track>& tracks,
                         std::vector<model::Via>& vias, const GlossOptions& opt) {
  GlossResult res;
  if (tracks.empty()) return res;

  std::set<NetId> skip(opt.skip_nets.begin(), opt.skip_nets.end());
  // Collect fixed pad centers (and through-hole pad centers) per net so we never remove a via/vertex anchored to a pad.
  std::map<std::pair<NetId, PtKey>, bool> pad_at;      // true if THT (all copper layers)
  std::map<LayerPtKey, bool> pad_on_layer;
  const model::LayerMask all_copper = board.copper_count() > 0 ? ((model::LayerMask{1} << board.copper_count()) - 1) : 0;
  for (const auto& p : board.pads) {
    if (p.net <= 0) continue;
    const bool tht = (p.copper & all_copper) == all_copper && board.copper_count() > 1;
    auto& entry = pad_at[{p.net, pt_key(p.pos)}];
    entry = entry || tht;
    for (int l = 0; l < board.copper_count(); ++l) {
      if (p.copper & model::layer_bit(l)) pad_on_layer[{p.net, l, p.pos.x, p.pos.y}] = true;
    }
  }
  // Also record existing board tracks/vias so we don't disconnect pre-routed copper.
  std::set<LayerPtKey> fixed_endpoint;
  for (const auto& t : board.tracks) {
    if (t.net <= 0) continue;
    fixed_endpoint.insert({t.net, t.layer, t.a.x, t.a.y});
    fixed_endpoint.insert({t.net, t.layer, t.b.x, t.b.y});
  }
  for (const auto& v : board.vias) {
    if (v.net <= 0) continue;
    for (int l = 0; l < board.copper_count(); ++l) fixed_endpoint.insert({v.net, l, v.pos.x, v.pos.y});
  }

  LiveSet live(board, rules, tracks, vias, opt.soft_zones);
  auto check_seg = [&](Point a, Point b, int layer, Coord width, NetId net) {
    ++res.checks;
    if (res.checks > opt.work_limit) {
      res.out_of_work = true;
      return false;
    }
    return live.obs.segment_ok(a, b, layer, width, net);
  };

  // ---- Stage 1: Redundant via-pair & THT-pad via elimination ----
  if (opt.reduce_vias && !vias.empty()) {
    // Build adjacency of alive new tracks per (net, layer, pt) and alive new vias per (net, pt).
    std::map<LayerPtKey, std::vector<std::size_t>> adj;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      if (!live.track_alive[i]) continue;
      const auto& t = tracks[i];
      adj[{t.net, t.layer, t.a.x, t.a.y}].push_back(i);
      adj[{t.net, t.layer, t.b.x, t.b.y}].push_back(i);
    }
    std::map<std::pair<NetId, PtKey>, std::vector<std::size_t>> via_at;
    for (std::size_t i = 0; i < vias.size(); ++i) {
      if (live.via_alive[i]) via_at[{vias[i].net, pt_key(vias[i].pos)}].push_back(i);
    }

    auto layers_of_via = [&](std::size_t vi) {
      std::vector<int> ls;
      const auto& v = vias[vi];
      for (int l = 0; l < board.copper_count(); ++l) {
        const auto it = adj.find({v.net, l, v.pos.x, v.pos.y});
        if (it != adj.end() && !it->second.empty()) ls.push_back(l);
      }
      return ls;
    };

    // Walk a degree-2 chain starting from `start_pt` along `first_track` on `layer` until hitting a via, pad, fixed endpoint, or branch.
    auto trace_chain = [&](NetId net, int layer, Point start_pt, std::size_t first_track, std::vector<std::size_t>& chain, Point& end_pt) -> bool {
      chain.clear();
      std::size_t cur_t = first_track;
      Point prev_pt = start_pt;
      for (;;) {
        if (!live.track_alive[cur_t] || tracks[cur_t].locked) return false;
        chain.push_back(cur_t);
        const Point nxt = tracks[cur_t].a == prev_pt ? tracks[cur_t].b : tracks[cur_t].a;
        const LayerPtKey lk{net, layer, nxt.x, nxt.y};
        const auto vit = via_at.find({net, pt_key(nxt)});
        const bool has_via = vit != via_at.end() && !vit->second.empty();
        const bool has_pad = pad_on_layer.count(lk) > 0;
        const bool has_fixed = fixed_endpoint.count(lk) > 0;
        const auto& inc = adj[lk];
        if (has_via || has_pad || has_fixed || inc.size() != 2) {
          end_pt = nxt;
          return true;
        }
        const std::size_t next_t = inc[0] == cur_t ? inc[1] : inc[0];
        if (std::find(chain.begin(), chain.end(), next_t) != chain.end()) return false;  // loop
        prev_pt = nxt;
        cur_t = next_t;
      }
    };

    for (std::size_t vi = 0; vi < vias.size() && !res.out_of_work; ++vi) {
      if (!live.via_alive[vi] || vias[vi].locked) continue;
      const auto& v1 = vias[vi];
      if (skip.count(v1.net)) continue;
      if (pad_at.count({v1.net, pt_key(v1.pos)})) continue;  // via sits on a pad
      const auto ls1 = layers_of_via(vi);
      if (ls1.size() != 2) continue;

      for (int idx_hop = 0; idx_hop < 2 && live.via_alive[vi] && !res.out_of_work; ++idx_hop) {
        const int l_hop = ls1[static_cast<std::size_t>(idx_hop)];
        const int l_main = ls1[static_cast<std::size_t>(1 - idx_hop)];
        const LayerPtKey k1{v1.net, l_hop, v1.pos.x, v1.pos.y};
        if (fixed_endpoint.count(k1) || adj[k1].size() != 1) continue;

        std::vector<std::size_t> chain;
        Point end_pt{};
        if (!trace_chain(v1.net, l_hop, v1.pos, adj[k1][0], chain, end_pt)) continue;

        // Case A: Chain ends at a second unlocked via v2 connecting the same two layers (l_hop, l_main).
        const auto vit2 = via_at.find({v1.net, pt_key(end_pt)});
        const LayerPtKey k2{v1.net, l_hop, end_pt.x, end_pt.y};
        if (vit2 != via_at.end() && vit2->second.size() == 1 && !fixed_endpoint.count(k2) && adj[k2].size() == 1 &&
            !pad_at.count({v1.net, pt_key(end_pt)})) {
          const std::size_t vi2 = vit2->second[0];
          if (vi2 != vi && live.via_alive[vi2] && !vias[vi2].locked) {
            const auto ls2 = layers_of_via(vi2);
            if (ls2.size() == 2 && ((ls2[0] == l_hop && ls2[1] == l_main) || (ls2[1] == l_hop && ls2[0] == l_main))) {
              for (const std::size_t ti : chain) live.hide_track(ti);
              live.hide_via(vi);
              live.hide_via(vi2);
              bool ok = true;
              for (const std::size_t ti : chain) {
                if (!check_seg(tracks[ti].a, tracks[ti].b, l_main, tracks[ti].width, tracks[ti].net)) {
                  ok = false;
                  break;
                }
              }
              if (ok) {
                live.via_alive[vi] = false;
                live.via_alive[vi2] = false;
                via_at[{v1.net, pt_key(v1.pos)}].clear();
                via_at[{v1.net, pt_key(end_pt)}].clear();
                for (const std::size_t ti : chain) {
                  auto& tr = tracks[ti];
                  auto& old_a = adj[{tr.net, tr.layer, tr.a.x, tr.a.y}];
                  old_a.erase(std::remove(old_a.begin(), old_a.end(), ti), old_a.end());
                  auto& old_b = adj[{tr.net, tr.layer, tr.b.x, tr.b.y}];
                  old_b.erase(std::remove(old_b.begin(), old_b.end(), ti), old_b.end());
                  tr.layer = l_main;
                  adj[{tr.net, tr.layer, tr.a.x, tr.a.y}].push_back(ti);
                  adj[{tr.net, tr.layer, tr.b.x, tr.b.y}].push_back(ti);
                  live.show_track(ti);
                }
                res.vias_removed += 2;
                res.tracks_moved_layer += static_cast<int>(chain.size());
                break;
              } else {
                live.show_via(vi);
                live.show_via(vi2);
                for (const std::size_t ti : chain) live.show_track(ti);
              }
            }
          }
        }

        // Case B: Chain ends at a through-hole pad (connects all copper layers) -> drop single via v1!
        const auto pit = pad_at.find({v1.net, pt_key(end_pt)});
        if (pit != pad_at.end() && pit->second && !fixed_endpoint.count(k2) && adj[k2].size() == 1) {
          for (const std::size_t ti : chain) live.hide_track(ti);
          live.hide_via(vi);
          bool ok = true;
          for (const std::size_t ti : chain) {
            if (!check_seg(tracks[ti].a, tracks[ti].b, l_main, tracks[ti].width, tracks[ti].net)) {
              ok = false;
              break;
            }
          }
          if (ok) {
            live.via_alive[vi] = false;
            via_at[{v1.net, pt_key(v1.pos)}].clear();
            for (const std::size_t ti : chain) {
              auto& tr = tracks[ti];
              auto& old_a = adj[{tr.net, tr.layer, tr.a.x, tr.a.y}];
              old_a.erase(std::remove(old_a.begin(), old_a.end(), ti), old_a.end());
              auto& old_b = adj[{tr.net, tr.layer, tr.b.x, tr.b.y}];
              old_b.erase(std::remove(old_b.begin(), old_b.end(), ti), old_b.end());
              tr.layer = l_main;
              adj[{tr.net, tr.layer, tr.a.x, tr.a.y}].push_back(ti);
              adj[{tr.net, tr.layer, tr.b.x, tr.b.y}].push_back(ti);
              live.show_track(ti);
            }
            res.vias_removed += 1;
            res.tracks_moved_layer += static_cast<int>(chain.size());
            break;
          } else {
            live.show_via(vi);
            for (const std::size_t ti : chain) live.show_track(ti);
          }
        }
      }
    }
  }

  // ---- Stage 2: Collinear merging & octilinear jog straightening ----
  if (opt.straighten && !res.out_of_work) {
    std::set<std::pair<NetId, PtKey>> alive_vias;
    for (std::size_t i = 0; i < vias.size(); ++i)
      if (live.via_alive[i]) alive_vias.insert({vias[i].net, pt_key(vias[i].pos)});

    auto build_adj = [&] {
      std::map<LayerPtKey, std::vector<std::size_t>> a;
      for (std::size_t i = 0; i < tracks.size(); ++i) {
        if (!live.track_alive[i]) continue;
        a[{tracks[i].net, tracks[i].layer, tracks[i].a.x, tracks[i].a.y}].push_back(i);
        a[{tracks[i].net, tracks[i].layer, tracks[i].b.x, tracks[i].b.y}].push_back(i);
      }
      return a;
    };

    for (int pass = 0; pass < 3 && !res.out_of_work; ++pass) {
      auto adj = build_adj();
      bool changed = false;
      for (const auto& [key, inc] : adj) {
        if (res.out_of_work) break;
        if (inc.size() != 2) continue;
        const auto [net, layer, px, py] = key;
        if (skip.count(net)) continue;
        const Point b{px, py};
        if (pad_on_layer.count(key) || fixed_endpoint.count(key) || alive_vias.count({net, pt_key(b)})) continue;
        const std::size_t i1 = inc[0], i2 = inc[1];
        if (!live.track_alive[i1] || !live.track_alive[i2]) continue;
        const auto& t1 = tracks[i1];
        const auto& t2 = tracks[i2];
        if (t1.locked || t2.locked || t1.width != t2.width) continue;
        const Point a = t1.a == b ? t1.b : t1.a;
        const Point c = t2.a == b ? t2.b : t2.a;
        if (a == c) continue;

        const bool col = is_collinear(a, b, c);
        if (!col && off_octilinear_segment(a, c)) continue;  // only shortcut to a clean octilinear segment
        // Check that replacing A->B->C with A->C does not introduce acute corners at A or C.
        if (!col) {
          const Point ac{c.x - a.x, c.y - a.y};
          const Point ca{-ac.x, -ac.y};
          auto makes_acute = [&](Point end_p, std::size_t self_idx, Point out_dir) {
            const auto it = adj.find({net, layer, end_p.x, end_p.y});
            if (it == adj.end()) return false;
            for (const std::size_t nb : it->second) {
              if (nb == self_idx || !live.track_alive[nb]) continue;
              const Point o = tracks[nb].a == end_p ? tracks[nb].b : tracks[nb].a;
              if (acute_turn(Point{end_p.x - o.x, end_p.y - o.y}, out_dir)) return true;
            }
            return false;
          };
          if (makes_acute(a, i1, ac) || makes_acute(c, i2, ca)) continue;
        }

        live.hide_track(i1);
        live.hide_track(i2);
        const bool ok = col ? true : check_seg(a, c, layer, t1.width, net);
        if (ok) {
          tracks[i1].a = a;
          tracks[i1].b = c;
          live.track_alive[i2] = false;
          live.show_track(i1);
          if (col) ++res.segments_merged;
          else ++res.jogs_straightened;
          changed = true;
        } else {
          live.show_track(i1);
          live.show_track(i2);
        }
      }
      if (!changed) break;
    }
  }

  // ---- Stage 3: Channel-centering (lateral clearance maximization) ----
  if (opt.center_tracks && opt.max_center_shift >= opt.min_center_shift && !res.out_of_work) {
    std::set<std::pair<NetId, PtKey>> alive_vias;
    for (std::size_t i = 0; i < vias.size(); ++i)
      if (live.via_alive[i]) alive_vias.insert({vias[i].net, pt_key(vias[i].pos)});

    std::map<LayerPtKey, std::vector<std::size_t>> adj;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
      if (!live.track_alive[i]) continue;
      adj[{tracks[i].net, tracks[i].layer, tracks[i].a.x, tracks[i].a.y}].push_back(i);
      adj[{tracks[i].net, tracks[i].layer, tracks[i].b.x, tracks[i].b.y}].push_back(i);
    }

    for (std::size_t i = 0; i < tracks.size() && !res.out_of_work; ++i) {
      if (!live.track_alive[i] || tracks[i].locked) continue;
      const auto& t = tracks[i];
      if (skip.count(t.net)) continue;
      bool horiz = false;
      if (!same_axis(t.a, t.b, horiz)) continue;

      const LayerPtKey ka{t.net, t.layer, t.a.x, t.a.y};
      const LayerPtKey kb{t.net, t.layer, t.b.x, t.b.y};
      if (pad_on_layer.count(ka) || pad_on_layer.count(kb) || fixed_endpoint.count(ka) || fixed_endpoint.count(kb)) continue;
      if (alive_vias.count({t.net, pt_key(t.a)}) || alive_vias.count({t.net, pt_key(t.b)})) continue;
      if (adj[ka].size() != 2 || adj[kb].size() != 2) continue;

      const std::size_t ia = adj[ka][0] == i ? adj[ka][1] : adj[ka][0];
      const std::size_t ib = adj[kb][0] == i ? adj[kb][1] : adj[kb][0];
      if (ia == ib || !live.track_alive[ia] || !live.track_alive[ib] || tracks[ia].locked || tracks[ib].locked) continue;

      const Point a0 = tracks[ia].a == t.a ? tracks[ia].b : tracks[ia].a;
      const Point b1 = tracks[ib].a == t.b ? tracks[ib].b : tracks[ib].a;
      // Require both adjacent legs to be perpendicular to segment `i` so shifting keeps all 3 segments strictly axis-aligned!
      bool ha = false, hb = false;
      if (!same_axis(a0, t.a, ha) || !same_axis(t.b, b1, hb) || ha == horiz || hb == horiz) continue;

      live.hide_track(i);
      live.hide_track(ia);
      live.hide_track(ib);

      auto shift_ok = [&](Coord d) -> bool {
        const Point na = horiz ? Point{t.a.x, t.a.y + d} : Point{t.a.x + d, t.a.y};
        const Point nb = horiz ? Point{t.b.x, t.b.y + d} : Point{t.b.x + d, t.b.y};
        // Don't collapse or invert either adjacent leg.
        if (horiz) {
          if ((t.a.y > a0.y && na.y <= a0.y) || (t.a.y < a0.y && na.y >= a0.y)) return false;
          if ((t.b.y > b1.y && nb.y <= b1.y) || (t.b.y < b1.y && nb.y >= b1.y)) return false;
        } else {
          if ((t.a.x > a0.x && na.x <= a0.x) || (t.a.x < a0.x && na.x >= a0.x)) return false;
          if ((t.b.x > b1.x && nb.x <= b1.x) || (t.b.x < b1.x && nb.x >= b1.x)) return false;
        }
        return check_seg(na, nb, t.layer, t.width, t.net) &&
               check_seg(a0, na, tracks[ia].layer, tracks[ia].width, tracks[ia].net) &&
               check_seg(nb, b1, tracks[ib].layer, tracks[ib].width, tracks[ib].net);
      };

      auto max_dir = [&](int sign) -> Coord {
        Coord lo = 0, hi = opt.max_center_shift;
        if (shift_ok(sign * hi)) return hi;
        for (int it = 0; it < 6 && !res.out_of_work; ++it) {
          const Coord mid = (lo + hi) / 2;
          if (mid - lo < 10'000) break;
          if (shift_ok(sign * mid)) lo = mid;
          else hi = mid;
        }
        return lo;
      };

      const Coord d_pos = max_dir(+1);
      const Coord d_neg = max_dir(-1);
      const Coord delta = (d_pos - d_neg) / 2;
      if (!res.out_of_work && std::llabs(delta) >= opt.min_center_shift && shift_ok(delta)) {
        const Point na = horiz ? Point{t.a.x, t.a.y + delta} : Point{t.a.x + delta, t.a.y};
        const Point nb = horiz ? Point{t.b.x, t.b.y + delta} : Point{t.b.x + delta, t.b.y};
        // Update endpoints on all 3 tracks and update adj keys cleanly.
        if (tracks[ia].a == t.a) tracks[ia].a = na;
        else tracks[ia].b = na;
        if (tracks[ib].a == t.b) tracks[ib].a = nb;
        else tracks[ib].b = nb;
        tracks[i].a = na;
        tracks[i].b = nb;
        adj.erase(ka);
        adj.erase(kb);
        adj[{t.net, t.layer, na.x, na.y}] = {i, ia};
        adj[{t.net, t.layer, nb.x, nb.y}] = {i, ib};
        ++res.tracks_centered;
      }
      live.show_track(i);
      live.show_track(ia);
      live.show_track(ib);
    }
  }

  live.compact();
  return res;
}

}  // namespace tmk::passes
