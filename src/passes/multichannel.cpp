// SPDX-License-Identifier: GPL-3.0-or-later
#include "passes/multichannel.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <queue>
#include <set>
#include <tuple>

#include "route/obstacles.hpp"

namespace tmk::passes {
namespace {

using model::NetId;
using model::Point;

int norm_deg(double a) {
  const int r = static_cast<int>(std::llround(a)) % 360;
  return r < 0 ? r + 360 : r;
}

// Rotate delta (dx, dy) in KiCad board coords (Y down) by CCW angle `rot_deg` in {0, 90, 180, 270}.
Point rotate_delta(Coord dx, Coord dy, int rot_deg) {
  switch (((rot_deg % 360) + 360) % 360) {
    case 90: return {dy, -dx};
    case 180: return {-dx, -dy};
    case 270: return {-dy, dx};
    default: return {dx, dy};
  }
}

std::string fp_sig(const model::Board& b, int fi) {
  const auto& fp = b.footprints[static_cast<std::size_t>(fi)];
  return fp.lib_id + "#" + std::to_string(fp.pads.size());
}

}  // namespace

Point transform_channel_point(const ChannelReplica& rep, Point p) {
  const Point d = rotate_delta(p.x - rep.origin_template.x, p.y - rep.origin_template.y, rep.rot_deg);
  return {rep.origin_replica.x + d.x, rep.origin_replica.y + d.y};
}

std::vector<ChannelGroup> detect_repeated_channels(const model::Board& board, const MultiChannelOptions& opt) {
  const std::size_t nfp = board.footprints.size();
  if (nfp < static_cast<std::size_t>(opt.min_footprints * 2)) return {};

  // Classify local vs. global nets by pad count (excluding power/ground / high-fanout nets).
  std::map<NetId, std::vector<int>> net_fps;
  std::map<NetId, int> net_pad_count;
  for (std::size_t fi = 0; fi < nfp; ++fi) {
    for (const int pi : board.footprints[fi].pads) {
      const NetId net = board.pads[static_cast<std::size_t>(pi)].net;
      if (net <= 0) continue;
      ++net_pad_count[net];
      auto& v = net_fps[net];
      if (v.empty() || v.back() != static_cast<int>(fi)) v.push_back(static_cast<int>(fi));
    }
  }
  std::set<NetId> local_nets;
  for (const auto& [net, cnt] : net_pad_count) {
    if (cnt >= 2 && cnt <= opt.max_local_net_pads && net_fps[net].size() >= 2) local_nets.insert(net);
  }

  // Build footprint adjacency via local nets and extract connected components.
  std::vector<std::vector<int>> adj(nfp);
  for (const NetId net : local_nets) {
    const auto& fps = net_fps[net];
    for (std::size_t i = 0; i < fps.size(); ++i)
      for (std::size_t j = i + 1; j < fps.size(); ++j) {
        adj[static_cast<std::size_t>(fps[i])].push_back(fps[j]);
        adj[static_cast<std::size_t>(fps[j])].push_back(fps[i]);
      }
  }

  std::vector<bool> vis(nfp, false);
  std::vector<std::vector<int>> comps;
  for (std::size_t fi = 0; fi < nfp; ++fi) {
    if (vis[fi] || adj[fi].empty()) continue;
    std::vector<int> c;
    std::queue<int> q;
    vis[fi] = true;
    q.push(static_cast<int>(fi));
    while (!q.empty()) {
      const int u = q.front();
      q.pop();
      c.push_back(u);
      for (const int v : adj[static_cast<std::size_t>(u)]) {
        if (!vis[static_cast<std::size_t>(v)]) {
          vis[static_cast<std::size_t>(v)] = true;
          q.push(v);
        }
      }
    }
    std::sort(c.begin(), c.end());
    if (static_cast<int>(c.size()) >= opt.min_footprints && static_cast<int>(c.size()) <= opt.max_footprints) {
      comps.push_back(std::move(c));
    }
  }

  // Group components by canonical footprint-signature multiset.
  std::map<std::vector<std::string>, std::vector<std::vector<int>>> buckets;
  for (auto& c : comps) {
    std::vector<std::string> sigs;
    sigs.reserve(c.size());
    for (const int fi : c) sigs.push_back(fp_sig(board, fi));
    std::sort(sigs.begin(), sigs.end());
    buckets[std::move(sigs)].push_back(std::move(c));
  }

  std::vector<ChannelGroup> groups;
  for (const auto& [sigs, members] : buckets) {
    if (members.size() < 2) continue;
    std::vector<bool> used(members.size(), false);
    for (std::size_t ti = 0; ti < members.size(); ++ti) {
      if (used[ti]) continue;
      const auto& tmpl = members[ti];
      // Collect local nets strictly inside `tmpl`.
      std::set<int> tmpl_set(tmpl.begin(), tmpl.end());
      std::set<NetId> tmpl_local;
      for (const int fi : tmpl) {
        for (const int pi : board.footprints[static_cast<std::size_t>(fi)].pads) {
          const NetId n = board.pads[static_cast<std::size_t>(pi)].net;
          if (!local_nets.count(n)) continue;
          bool all_inside = true;
          for (const int f2 : net_fps[n])
            if (!tmpl_set.count(f2)) {
              all_inside = false;
              break;
            }
          if (all_inside) tmpl_local.insert(n);
        }
      }
      if (tmpl_local.empty()) continue;

      ChannelGroup grp;
      grp.template_footprints = tmpl;
      grp.template_local_nets.assign(tmpl_local.begin(), tmpl_local.end());

      const int anchor0 = tmpl[0];
      const auto& fp0 = board.footprints[static_cast<std::size_t>(anchor0)];
      const std::string sig0 = fp_sig(board, anchor0);

      for (std::size_t ri = ti + 1; ri < members.size(); ++ri) {
        if (used[ri]) continue;
        const auto& cand = members[ri];
        bool matched = false;

        for (const int anchor_r : cand) {
          if (matched) break;
          if (fp_sig(board, anchor_r) != sig0) continue;
          const auto& fpr = board.footprints[static_cast<std::size_t>(anchor_r)];
          const int rot = norm_deg(fpr.angle - fp0.angle);
          if (rot != 0 && rot != 90 && rot != 180 && rot != 270) continue;

          ChannelReplica rep;
          rep.anchor_template_fp = anchor0;
          rep.anchor_replica_fp = anchor_r;
          rep.origin_template = fp0.pos;
          rep.origin_replica = fpr.pos;
          rep.rot_deg = rot;
          rep.footprints.resize(tmpl.size(), -1);

          std::set<int> claimed;
          bool geom_ok = true;
          for (std::size_t k = 0; k < tmpl.size(); ++k) {
            const int f_t = tmpl[k];
            const auto& ft = board.footprints[static_cast<std::size_t>(f_t)];
            const Point want = transform_channel_point(rep, ft.pos);
            const int want_rot = norm_deg(ft.angle + rot);
            const std::string want_sig = fp_sig(board, f_t);
            int best_fr = -1;
            for (const int f_r : cand) {
              if (claimed.count(f_r) || fp_sig(board, f_r) != want_sig) continue;
              const auto& fr = board.footprints[static_cast<std::size_t>(f_r)];
              if (norm_deg(fr.angle) != want_rot) continue;
              if (std::llabs(fr.pos.x - want.x) <= opt.pos_tol && std::llabs(fr.pos.y - want.y) <= opt.pos_tol) {
                best_fr = f_r;
                break;
              }
            }
            if (best_fr < 0) {
              geom_ok = false;
              break;
            }
            rep.footprints[k] = best_fr;
            claimed.insert(best_fr);
          }
          if (!geom_ok) continue;

          // Verify local-net bijection across all matched footprints' pads (matched by pad number).
          std::map<NetId, NetId> fwd, rev;
          bool net_ok = true;
          for (std::size_t k = 0; k < tmpl.size() && net_ok; ++k) {
            const auto& ft = board.footprints[static_cast<std::size_t>(tmpl[k])];
            const auto& fr = board.footprints[static_cast<std::size_t>(rep.footprints[k])];
            std::map<std::string, NetId> rpad_net;
            for (const int pi : fr.pads) rpad_net[board.pads[static_cast<std::size_t>(pi)].number] = board.pads[static_cast<std::size_t>(pi)].net;
            for (const int pi : ft.pads) {
              const auto& p = board.pads[static_cast<std::size_t>(pi)];
              if (!tmpl_local.count(p.net)) continue;
              const auto it = rpad_net.find(p.number);
              if (it == rpad_net.end() || it->second <= 0 || it->second == p.net) {
                net_ok = false;
                break;
              }
              const NetId rn = it->second;
              if ((fwd.count(p.net) && fwd[p.net] != rn) || (rev.count(rn) && rev[rn] != p.net)) {
                net_ok = false;
                break;
              }
              fwd[p.net] = rn;
              rev[rn] = p.net;
            }
          }
          if (!net_ok || fwd.size() != tmpl_local.size()) continue;

          rep.net_map = std::move(fwd);
          grp.replicas.push_back(std::move(rep));
          used[ri] = true;
          matched = true;
        }
      }
      if (!grp.replicas.empty()) {
        used[ti] = true;
        groups.push_back(std::move(grp));
      }
    }
  }
  return groups;
}

ReplicateResult replicate_channel_copper(const model::Board& board, const model::DesignRules& rules,
                                         const std::vector<ChannelGroup>& groups,
                                         const std::vector<model::Track>& template_tracks,
                                         const std::vector<model::Via>& template_vias,
                                         std::vector<model::Track>& out_tracks, std::vector<model::Via>& out_vias,
                                         bool soft_zones) {
  ReplicateResult res;
  res.groups_found = static_cast<int>(groups.size());
  if (groups.empty()) return res;

  // Index available template tracks and vias by net (both newly routed and pre-routed on board).
  std::map<NetId, std::vector<model::Track>> t_by_net;
  std::map<NetId, std::vector<model::Via>> v_by_net;
  for (const auto& t : board.tracks)
    if (t.net > 0) t_by_net[t.net].push_back(t);
  for (const auto& t : template_tracks)
    if (t.net > 0) t_by_net[t.net].push_back(t);
  for (const auto& v : board.vias)
    if (v.net > 0) v_by_net[v.net].push_back(v);
  for (const auto& v : template_vias)
    if (v.net > 0) v_by_net[v.net].push_back(v);

  model::Board w = board;
  route::Obstacles obs(w, rules);
  obs.set_soft_zones(soft_zones);
  for (const auto& t : template_tracks) {
    w.tracks.push_back(t);
    obs.add_track(static_cast<int>(w.tracks.size()) - 1, 0);
  }
  for (const auto& v : template_vias) {
    w.vias.push_back(v);
    obs.add_via(static_cast<int>(w.vias.size()) - 1, 0);
  }

  for (const auto& grp : groups) {
    res.replicas_found += static_cast<int>(grp.replicas.size());
    for (const auto& rep : grp.replicas) {
      for (const auto& [t_net, r_net] : rep.net_map) {
        const auto tit = t_by_net.find(t_net);
        const auto vit = v_by_net.find(t_net);
        const bool has_t = tit != t_by_net.end() && !tit->second.empty();
        const bool has_v = vit != v_by_net.end() && !vit->second.empty();
        if (!has_t && !has_v) continue;

        std::vector<model::Track> cand_t;
        std::vector<model::Via> cand_v;
        bool ok = true;
        if (has_t) {
          cand_t.reserve(tit->second.size());
          for (const auto& t : tit->second) {
            model::Track nt = t;
            nt.net = r_net;
            nt.locked = false;
            nt.a = transform_channel_point(rep, t.a);
            nt.b = transform_channel_point(rep, t.b);
            if (!obs.segment_ok(nt.a, nt.b, nt.layer, nt.width, nt.net)) {
              ok = false;
              break;
            }
            cand_t.push_back(nt);
          }
        }
        if (ok && has_v) {
          cand_v.reserve(vit->second.size());
          for (const auto& v : vit->second) {
            model::Via nv = v;
            nv.net = r_net;
            nv.locked = false;
            nv.pos = transform_channel_point(rep, v.pos);
            if (!obs.via_ok(nv.pos, nv.size, nv.drill, nv.net, 0)) {
              ok = false;
              break;
            }
            cand_v.push_back(nv);
          }
        }
        if (!ok) {
          ++res.nets_skipped_drc;
          continue;
        }
        for (const auto& nt : cand_t) {
          w.tracks.push_back(nt);
          obs.add_track(static_cast<int>(w.tracks.size()) - 1, 0);
          out_tracks.push_back(nt);
          ++res.tracks_added;
        }
        for (const auto& nv : cand_v) {
          w.vias.push_back(nv);
          obs.add_via(static_cast<int>(w.vias.size()) - 1, 0);
          out_vias.push_back(nv);
          ++res.vias_added;
        }
        ++res.nets_replicated;
      }
    }
  }
  return res;
}

}  // namespace tmk::passes
