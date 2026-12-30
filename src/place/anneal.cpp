// SPDX-License-Identifier: GPL-3.0-or-later
#include "place/anneal.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <map>
#include <memory>
#include <thread>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "place/anneal_state.hpp"
#include "place/global.hpp"

namespace tmk::place {

namespace detail {

namespace {
constexpr std::uint32_t kStageAnneal = 0x504C4145u;  // "PLAE"
}  // namespace

Annealer::Annealer(const Problem& p, const std::vector<std::vector<int>>& pn, const Placement& start, const AnnealOptions& o, int stream)
    : p_(p), pn_(pn), o_(o), pl_(start), L_(p), rng_(o.seed, kStageAnneal, static_cast<std::uint64_t>(stream)) {
  alpha_ = alpha_units(o.alpha_cross_mm);
  beta_ = beta_units(o.beta_congestion);
  L_.reset(pl_);
  for (std::size_t i = 0; i < p.parts.size(); ++i)
    if (p.parts[i].movable) movable_.push_back(static_cast<int>(i));
  for (int f : o.focus)
    if (f >= 0 && z(f) < p.parts.size() && p.parts[z(f)].movable) focus_.push_back(f);
  std::sort(focus_.begin(), focus_.end());
  focus_.erase(std::unique(focus_.begin(), focus_.end()), focus_.end());
  // Swap groups.
  std::map<std::pair<std::uint64_t, long>, int> gid;
  group_.assign(p.parts.size(), -1);
  for (int i : movable_) {
    const Part& pt = p.parts[z(i)];
    const long ang = std::lround(std::fmod(geom::norm_deg(pt.angle0), 90.0) * 1000);
    auto [it, ins] = gid.emplace(std::make_pair(pt.shape_key, ang), static_cast<int>(groups_.size()));
    if (ins) groups_.emplace_back();
    group_[z(i)] = it->second;
    groups_[z(it->second)].push_back(i);
  }
  hp_.assign(p.nets.size(), 0);
  for (std::size_t n = 0; n < p.nets.size(); ++n) {
    hp_[n] = net_hpwl(p, pl_, static_cast<int>(n));
    whp_ += p.nets[n].weight * hp_[n];
  }
  // Dense SoA airwire segment store centred on the board region (exact int32_t offsets up to ±2 m).
  gox_ = (p.region.x0 + p.region.x1) / 2;
  goy_ = (p.region.y0 + p.region.y1) / 2;
  net_ids_.assign(p.nets.size(), {});
  if (alpha_ > 0) {
    std::vector<GridSeg> tmp;
    for (std::size_t n = 0; n < p.nets.size(); ++n)
      if (p.nets[n].signal) {
        mst_of(static_cast<int>(n), tmp);
        insert_segs(static_cast<int>(n), tmp);
      }
    cross_ = count_crossings(p, pl_);
  }
  if (beta_ > 0) {
    cmap_ = o.congestion ? *o.congestion : make_congestion_map(p);
    demand_ = rudy_demand(p, pl_, cmap_);
    ovf_ = total_overflow(cmap_, demand_);
    nbox_.assign(p.nets.size(), Box{});
    for (std::size_t n = 0; n < p.nets.size(); ++n)
      if (rudy_net(p, static_cast<int>(n))) nbox_[n] = net_box(p, pl_, static_cast<int>(n));
    bstamp_.assign(cmap_.size(), 0);
    saved_.assign(cmap_.size(), 0);
  }
  if (o.flip) {
    sides_ = true;
    via_ = via_units(o.via_mm);
    for (int i : movable_)
      if (p.parts[z(i)].may_flip()) flippable_.push_back(i);
    side_cnt_.resize(p.nets.size());
    for (std::size_t n = 0; n < p.nets.size(); ++n) {
      side_cnt_[n] = side_counts(p, pl_, static_cast<int>(n));
      vias_ += p.nets[n].weight * std::min(side_cnt_[n][0], side_cnt_[n][1]);
    }
  }
  const Coord w = p.region.x1 - p.region.x0, h = p.region.y1 - p.region.y0;
  r0_ = o.refine ? 5'000'000 : std::min<Coord>(std::max(w, h) / 4, 20'000'000);
  r0_ = std::max<Coord>(r0_, 500'000);
  best_pl_ = pl_;
  best_cost_ = start_cost_ = cost();
}

double Annealer::estimate_t0(double p0) {
  if (movable_.empty()) return 1.0;
  double up = 0;
  int nup = 0;
  for (int k = 0; k < 200; ++k) {
    Move m;
    if (!propose_shift(m, r0_)) continue;
    const std::int64_t d = evaluate(m);
    revert(m);
    if (d > 0) {
      up += static_cast<double>(d);
      ++nup;
    }
  }
  return nup ? (up / nup) / -std::log(p0) : 1.0;
}

void Annealer::note_best() {
  if (cost() < best_cost_) {
    best_cost_ = cost();
    best_pl_.pos = pl_.pos;
    best_pl_.rot = pl_.rot;
  }
}

void Annealer::step(Slot& s) {
  if (o_.trace_every > 0 && steps_++ % o_.trace_every == 0) {
    trace_.push_back(pl_);
    trace_t_.push_back(trace_now());
  }
  // Shift radius adapts to keep the acceptance ratio of shift moves near 0.44 (Lam & Delosme, "Performance
  // of a new annealing schedule", DAC 1988).
  if (s.tried >= 500) {
    const double acc = static_cast<double>(s.acc) / static_cast<double>(s.tried);
    s.radius = std::clamp(s.radius * (acc > 0.44 ? 1.15 : 0.87), 50'000.0, static_cast<double>(r0_));
    s.tried = s.acc = 0;
  }
  if (lns_on_ && o_.lns_rate > 0 && next() < o_.lns_rate) {
    lns_step();
    note_best();
    return;
  }
  const Coord rad = static_cast<Coord>(s.radius);
  Move m;
  // The flip draw happens only when flips are possible, so runs without them use the same random stream as before.
  const bool flip = !flippable_.empty() && next() < o_.flip_rate;
  const double u = flip ? 1.0 : next();
  bool ok;
  const bool shift = !flip && u < 0.45;
  if (flip) ok = propose_flip(m, rad);
  else if (shift) ok = propose_shift(m, rad);
  else if (u < 0.60) ok = propose_median(m, rad);
  else if (u < 0.72) ok = propose_rotate(m);
  else if (u < 0.84) ok = propose_swap(m);
  else ok = propose_swap_near(m, rad);
  ++moves_;
  if (!ok) return;
  if (shift) ++s.tried;
  const std::int64_t d = evaluate(m);
  const double v = next();
  const bool accept = d <= 0 || v < std::exp(-static_cast<double>(d) / s.t);
  if (!accept || !legal(m)) {
    if (accept) ++illegal_;
    revert(m);
    return;
  }
  if (shift) ++s.acc;
  commit(m);
  ++accepted_;
  note_best();
}

void Annealer::run(std::uint64_t moves, std::chrono::steady_clock::time_point deadline, bool has_deadline) {
  if (movable_.empty()) return;
  const double t0 = estimate_t0(o_.refine ? 0.05 : 0.3);
  constexpr double tend_ratio = 1e-4;
  const double ln_ratio = std::log(tend_ratio);
  Slot s;
  s.radius = static_cast<double>(r0_);
  const std::uint64_t start = moves_;
  for (std::uint64_t k = 0; moves_ - start < moves; ++k) {
    if (has_deadline && (k & 1023) == 0 && std::chrono::steady_clock::now() > deadline) {
      time_limited_ = true;
      break;
    }
    const double frac = static_cast<double>(moves_ - start) / static_cast<double>(moves);
    s.t = t0 * std::exp(ln_ratio * frac);
    lns_on_ = frac >= 1.0 - kLnsPhase;
    step(s);
  }
}

void Annealer::sweep(Slot& s, std::uint64_t n) {
  if (movable_.empty()) return;
  const std::uint64_t start = moves_;
  while (moves_ - start < n) step(s);
}

bool Annealer::propose_shift(Move& m, Coord radius) {
  const int a = pick_movable();
  const Coord dx = static_cast<Coord>((next() * 2 - 1) * static_cast<double>(radius));
  const Coord dy = static_cast<Coord>((next() * 2 - 1) * static_cast<double>(radius));
  const Point q{snap(pl_.pos[z(a)].x + dx), snap(pl_.pos[z(a)].y + dy)};
  if (q == pl_.pos[z(a)]) return false;
  return single(m, a, q, pl_.rot[z(a)]);
}

bool Annealer::median_target(int a, int r, Point& out) const {
  auto& xs = med_xs_;
  auto& ys = med_ys_;
  xs.clear();
  ys.clear();
  for (int n : pn_[z(a)]) {
    Coord x0 = LLONG_MAX, x1 = LLONG_MIN, y0 = LLONG_MAX, y1 = LLONG_MIN;
    if (const PNet& hn = p_.nets[z(n)]; !hn.alt_pins.empty()) {
      // A held tie (D202): the capacitor's target is its nearest candidate pin; an IC is not pulled by it.
      if (p_.pins[z(hn.pins[0])].part != a) continue;
      const Point c = pl_.pin(p_, hn.pins[0]);
      Point best = pl_.pin(p_, hn.pins[1]);
      auto dist = [&](Point q) -> Coord { return (q.x > c.x ? q.x - c.x : c.x - q.x) + (q.y > c.y ? q.y - c.y : c.y - q.y); };
      Coord bd = dist(best);
      for (int pi : hn.alt_pins) {
        const Point q = pl_.pin(p_, pi);
        if (const Coord d = dist(q); d < bd) best = q, bd = d;
      }
      xs.emplace_back(best.x, hn.weight);
      xs.emplace_back(best.x, hn.weight);
      ys.emplace_back(best.y, hn.weight);
      ys.emplace_back(best.y, hn.weight);
      continue;
    }
    for (int pi : p_.nets[z(n)].pins) {
      if (p_.pins[z(pi)].part == a) continue;
      const Point q = pl_.pin(p_, pi);
      x0 = std::min(x0, q.x);
      x1 = std::max(x1, q.x);
      y0 = std::min(y0, q.y);
      y1 = std::max(y1, q.y);
    }
    const PNet& net = p_.nets[z(n)];
    const int w = net.weight;
    if (net.has_ax) x0 = std::min(x0, net.ax), x1 = std::max(x1, net.ax);  // edge pulls: fixed coordinates
    if (net.has_ay) y0 = std::min(y0, net.ay), y1 = std::max(y1, net.ay);
    if (x0 <= x1) {
      xs.emplace_back(x0, w);
      xs.emplace_back(x1, w);
    }
    if (y0 <= y1) {
      ys.emplace_back(y0, w);
      ys.emplace_back(y1, w);
    }
  }
  // Without edge pulls both axes are empty or both are not; a one-axis edge pull alone leaves the other axis where
  // the part is.
  if (xs.empty() && ys.empty()) return false;
  auto wmedian = [](std::vector<std::pair<Coord, int>>& v) {
    std::sort(v.begin(), v.end());
    long tot = 0;
    for (const auto& e : v) tot += e.second;
    long acc = 0;
    for (const auto& e : v) {
      acc += e.second;
      if (2 * acc >= tot) return e.first;
    }
    return v.back().first;
  };
  // The part's pin centroid sits at the median.
  Point mean{};
  const auto& pins = p_.parts[z(a)].pins;
  for (int pi : pins) mean = mean + p_.pins[z(pi)].off[z(r)];
  if (!pins.empty()) mean = Point{mean.x / static_cast<Coord>(pins.size()), mean.y / static_cast<Coord>(pins.size())};
  out = Point{xs.empty() ? pl_.pos[z(a)].x : wmedian(xs) - mean.x, ys.empty() ? pl_.pos[z(a)].y : wmedian(ys) - mean.y};
  return true;
}

// Weighted median of the bounding intervals of the part's nets (other pins only): the exact HPWL optimum
// for a point-like part in each axis.
bool Annealer::propose_median(Move& m, Coord radius) {
  const int a = pick_movable();
  Point t;
  if (!median_target(a, pl_.rot[z(a)], t)) return false;
  const Coord j = std::max<Coord>(radius / 8, 20'000);
  const Coord jx = static_cast<Coord>((next() * 2 - 1) * static_cast<double>(j));
  const Coord jy = static_cast<Coord>((next() * 2 - 1) * static_cast<double>(j));
  const Point q{snap(t.x + jx), snap(t.y + jy)};
  if (q == pl_.pos[z(a)]) return false;
  return single(m, a, q, pl_.rot[z(a)]);
}

bool Annealer::propose_rotate(Move& m) {
  const int a = pick_movable();
  const int r0 = pl_.rot[z(a)];
  const int r = with_turn(r0, r0 + 1 + static_cast<int>(next_u64() % 3));
  const Point c = pl_.pos[z(a)] + body_centre(p_.parts[z(a)], r0);
  const Point q = c - body_centre(p_.parts[z(a)], r);
  return single(m, a, snap(q), static_cast<std::uint8_t>(r));
}

// Flip to the other side (any of the four turns there): about the body centre, or (half of the time) to the
// weighted median of the part's nets with a small jitter, e.g. under the IC it connects to.
bool Annealer::propose_flip(Move& m, Coord radius) {
  const int a = flippable_[z(static_cast<int>(next_u64() % flippable_.size()))];
  const int r0 = pl_.rot[z(a)];
  const auto r = static_cast<std::uint8_t>(((r0 & kFlipBit) ^ kFlipBit) | static_cast<int>(next_u64() % 4));
  Point q = pl_.pos[z(a)] + body_centre(p_.parts[z(a)], r0) - body_centre(p_.parts[z(a)], r);
  if (next() < 0.5) {
    Point t;
    if (median_target(a, r, t)) {
      const Coord j = std::max<Coord>(radius / 8, 20'000);
      q = t + Point{static_cast<Coord>((next() * 2 - 1) * static_cast<double>(j)), static_cast<Coord>((next() * 2 - 1) * static_cast<double>(j))};
    }
  }
  return single(m, a, snap(q), r);
}

bool Annealer::propose_swap(Move& m) {
  const int a = pick_movable();
  const auto& g = groups_[z(group_[z(a)])];
  if (g.size() < 2) return false;
  int b = g[z(static_cast<int>(next_u64() % (g.size() - 1)))];
  if (b == a) b = g.back();
  const Part& pa = p_.parts[z(a)];
  const Part& pb = p_.parts[z(b)];
  // Same orientation class: angle0 differs by a multiple of 90°, so the absolute angles can be exchanged.
  const int dk = static_cast<int>(std::lround(geom::norm_deg(pb.angle0 - pa.angle0) / 90.0)) & 3;
  m.n = 2;
  m.part[0] = a;
  m.part[1] = b;
  m.old_pos[0] = pl_.pos[z(a)];
  m.old_pos[1] = pl_.pos[z(b)];
  m.old_rot[0] = pl_.rot[z(a)];
  m.old_rot[1] = pl_.rot[z(b)];
  m.pos[0] = pl_.pos[z(b)];
  m.pos[1] = pl_.pos[z(a)];
  m.rot[0] = swap_state(pl_.rot[z(b)], dk);
  m.rot[1] = swap_state(pl_.rot[z(a)], -dk);
  // Parts on different sides exchange sides too: both must be allowed to flip.
  if (flipped(m.rot[0]) != flipped(m.old_rot[0]) && !(pa.may_flip() && pb.may_flip())) return false;
  return true;
}

// Exchange the body centres of two movable parts within `radius` of each other (any footprints; each keeps
// its rotation).
bool Annealer::propose_swap_near(Move& m, Coord radius) {
  const int a = pick_movable();
  const Point ca = pl_.pos[z(a)] + body_centre(p_.parts[z(a)], pl_.rot[z(a)]);
  near_.clear();
  L_.neighbours(Box{ca.x - radius, ca.y - radius, ca.x + radius, ca.y + radius}, near_);
  std::sort(near_.begin(), near_.end());
  near_.erase(std::remove_if(near_.begin(), near_.end(), [&](int b) { return b == a || !p_.parts[z(b)].movable; }), near_.end());
  if (near_.empty()) return false;
  const int b = near_[z(static_cast<int>(next_u64() % near_.size()))];
  const Point cb = pl_.pos[z(b)] + body_centre(p_.parts[z(b)], pl_.rot[z(b)]);
  m.n = 2;
  m.part[0] = a;
  m.part[1] = b;
  m.old_pos[0] = pl_.pos[z(a)];
  m.old_pos[1] = pl_.pos[z(b)];
  m.old_rot[0] = m.rot[0] = pl_.rot[z(a)];
  m.old_rot[1] = m.rot[1] = pl_.rot[z(b)];
  m.pos[0] = snap(cb - body_centre(p_.parts[z(a)], m.rot[0]));
  m.pos[1] = snap(ca - body_centre(p_.parts[z(b)], m.rot[1]));
  return true;
}

bool Annealer::single(Move& m, int a, Point q, std::uint8_t r) {
  m.n = 1;
  m.part[0] = a;
  m.old_pos[0] = pl_.pos[z(a)];
  m.old_rot[0] = pl_.rot[z(a)];
  m.pos[0] = q;
  m.rot[0] = r;
  return true;
}

void Annealer::touch_bin(std::size_t k) {
  if (bstamp_[k] == bepoch_) return;
  bstamp_[k] = bepoch_;
  saved_[k] = demand_[k];
  touched_.push_back(k);
}

// Applies the move to pl_ and returns the cost delta (pl_ stays modified; call revert or commit).
std::int64_t Annealer::evaluate(const Move& m, bool compute_old_c) {
  for (int k = 0; k < m.n; ++k) {
    pl_.pos[z(m.part[z(k)])] = m.pos[z(k)];
    pl_.rot[z(m.part[z(k)])] = m.rot[z(k)];
  }
  nets_.clear();
  for (int k = 0; k < m.n; ++k) nets_.insert(nets_.end(), pn_[z(m.part[z(k)])].begin(), pn_[z(m.part[z(k)])].end());
  if (m.n > 1) {
    std::sort(nets_.begin(), nets_.end());
    nets_.erase(std::unique(nets_.begin(), nets_.end()), nets_.end());
  }
  const std::size_t nnets = nets_.size();
  new_hp_.resize(nnets);
  if (beta_ > 0) new_box_.resize(nnets);
  std::int64_t d = 0;
  for (std::size_t k = 0; k < nnets; ++k) {
    const int n = nets_[k];
    const PNet& net = p_.nets[z(n)];
    if (beta_ > 0 && net.signal && net.pins.size() >= 2 && !net.affinity) {
      // Single pass computes both the RUDY pin bounding box and the HPWL (with optional edge pulls).
      Coord x0 = LLONG_MAX, x1 = LLONG_MIN, y0 = LLONG_MAX, y1 = LLONG_MIN;
      for (int pi : net.pins) {
        const Point q = pl_.pin(p_, pi);
        if (q.x < x0) x0 = q.x;
        if (q.x > x1) x1 = q.x;
        if (q.y < y0) y0 = q.y;
        if (q.y > y1) y1 = q.y;
      }
      new_box_[k] = Box{x0, y0, x1, y1};
      if (net.has_ax) {
        if (net.ax < x0) x0 = net.ax;
        if (net.ax > x1) x1 = net.ax;
      }
      if (net.has_ay) {
        if (net.ay < y0) y0 = net.ay;
        if (net.ay > y1) y1 = net.ay;
      }
      new_hp_[k] = (x1 - x0) + (y1 - y0);
    } else {
      new_hp_[k] = net_hpwl(p_, pl_, n);
      if (beta_ > 0 && rudy_net(p_, n)) new_box_[k] = net_box(p_, pl_, n);
    }
    d += net.weight * (new_hp_[k] - hp_[z(n)]);
  }
  dcross_ = 0;
  last_old_c_ = 0;
  last_used_diff_ = false;
  if (alpha_ > 0) {
    cnets_.clear();
    for (int n : nets_)
      if (p_.nets[z(n)].signal) cnets_.push_back(n);
    const std::size_t ncn = cnets_.size();
    if (ncn > 0) {
      if (new_segs_.size() < ncn) new_segs_.resize(ncn);
      masked_pos_.clear();
      if (!compute_old_c) {
        // Exact differential crossing delta: unchanged segments of affected nets stay active in the SoA
        // (U = G \ old_diff), so both SIMD scans and within_flat() run ONLY on segments that actually changed.
        last_used_diff_ = true;
        old_diff_ids_.clear();
        old_diff_segs_.clear();
        new_diff_segs_.clear();
        for (std::size_t k = 0; k < ncn; ++k) {
          const int n = cnets_[k];
          mst_of(n, new_segs_[k]);
          const auto& oids = net_ids_[z(n)];
          const auto& ns = new_segs_[k];
          const std::size_t nsz = ns.size();
          new_matched_.assign(nsz, 0);
          for (int id : oids) {
            const std::size_t pos = z(id_to_pos_[z(id)]);
            const GridSeg& os = a_segs_[pos];
            bool found = false;
            for (std::size_t j = 0; j < nsz; ++j) {
              if (!new_matched_[j] && os.same_geom(ns[j])) {
                new_matched_[j] = 1;
                found = true;
                break;
              }
            }
            if (!found) {
              old_diff_ids_.push_back(id);
              old_diff_segs_.push_back(os);
              masked_pos_.emplace_back(pos, ax0_[pos]);
              ax0_[pos] = INT32_MAX;
            }
          }
          for (std::size_t j = 0; j < nsz; ++j)
            if (!new_matched_[j]) new_diff_segs_.push_back(ns[j]);
        }
        std::int64_t old_c = 0, new_c = 0;
        for (const GridSeg& s : old_diff_segs_) old_c += soa_cross(s);
        for (const GridSeg& s : new_diff_segs_) new_c += soa_cross(s);
        for (const auto& [pos, saved] : masked_pos_) ax0_[pos] = saved;
        if (old_diff_segs_.size() >= 2) old_c += within_flat(old_diff_segs_);
        if (new_diff_segs_.size() >= 2) new_c += within_flat(new_diff_segs_);
        dcross_ = new_c - old_c;
      } else {
        std::int64_t old_c = 0, new_c = 0;
        if (old_segs_.size() < ncn) old_segs_.resize(ncn);
        for (std::size_t k = 0; k < ncn; ++k) {
          auto& os = old_segs_[k];
          os.clear();
          for (int id : net_ids_[z(cnets_[k])]) {
            const std::size_t pos = z(id_to_pos_[z(id)]);
            os.push_back(a_segs_[pos]);
            masked_pos_.emplace_back(pos, ax0_[pos]);
            ax0_[pos] = INT32_MAX;
          }
          mst_of(cnets_[k], new_segs_[k]);
        }
        for (std::size_t k = 0; k < ncn; ++k) {
          for (const GridSeg& s : old_segs_[k]) old_c += soa_cross(s);
          for (const GridSeg& s : new_segs_[k]) new_c += soa_cross(s);
        }
        for (const auto& [pos, saved] : masked_pos_) ax0_[pos] = saved;
        if (ncn >= 2) {
          old_c += within(old_segs_, ncn);
          new_c += within(new_segs_, ncn);
        }
        dcross_ = new_c - old_c;
        last_old_c_ = old_c;
      }
    }
  }
  dovf_ = 0;
  if (beta_ > 0) {
    if (++bepoch_ == 0) {
      std::fill(bstamp_.begin(), bstamp_.end(), 0);
      bepoch_ = 1;
    }
    touched_.clear();
    auto touch = [this](std::size_t k) { touch_bin(k); };
    for (std::size_t k = 0; k < nnets; ++k) {
      const int n = nets_[k];
      if (!rudy_net(p_, n)) continue;
      add_box_demand(cmap_, nbox_[z(n)], -1, demand_, touch);
      add_box_demand(cmap_, new_box_[k], +1, demand_, touch);
    }
    for (int k = 0; k < m.n; ++k) {
      const Part& pt = p_.parts[z(m.part[z(k)])];
      for (int pi : pt.pins) {
        const auto& off = p_.pins[z(pi)].off;
        const std::size_t b0 = z(cmap_.bin(m.old_pos[z(k)] + off[m.old_rot[z(k)]]));
        const std::size_t b1 = z(cmap_.bin(m.pos[z(k)] + off[m.rot[z(k)]]));
        if (b0 == b1) continue;
        touch_bin(b0);
        touch_bin(b1);
        demand_[b0] -= cmap_.pin_demand;
        demand_[b1] += cmap_.pin_demand;
      }
    }
    for (std::size_t k : touched_) dovf_ += bin_overflow(demand_[k], cmap_.cap[k]) - bin_overflow(saved_[k], cmap_.cap[k]);
  }
  dvia_ = 0;
  side_saved_.clear();
  if (sides_) {
    for (int k = 0; k < m.n; ++k) {
      if (flipped(m.rot[z(k)]) == flipped(m.old_rot[z(k)])) continue;
      const Part& pt = p_.parts[z(m.part[z(k)])];
      const int from = pt.side_in(m.old_rot[z(k)]), to = 1 - from;
      for (int pi : pt.pins) {
        const Pin& q = p_.pins[z(pi)];
        if (!q.one_side || p_.nets[z(q.net)].affinity) continue;
        auto& c = side_cnt_[z(q.net)];
        if (std::none_of(side_saved_.begin(), side_saved_.end(), [&](const auto& e) { return e.first == q.net; })) side_saved_.emplace_back(q.net, c);
        --c[z(from)];
        ++c[z(to)];
      }
    }
    for (const auto& [n, old] : side_saved_) {
      const auto& c = side_cnt_[z(n)];
      dvia_ += p_.nets[z(n)].weight * (std::min(c[0], c[1]) - std::min(old[0], old[1]));
    }
  }
  return d + alpha_ * dcross_ + beta_ * dovf_ + via_ * dvia_;
}

bool Annealer::legal(const Move& m) const {
  for (int k = 0; k < m.n; ++k) {
    const int a = m.part[z(k)];
    if (!L_.inside_ok(a, m.pos[z(k)], m.rot[z(k)])) return false;
    if (L_.find_conflict(a, m.pos[z(k)], m.rot[z(k)], m.n > 1 ? m.part[z(1 - k)] : -1) >= 0) return false;
  }
  if (m.n == 2 && L_.pair_conflict(m.part[0], m.pos[0], m.rot[0], m.part[1], m.pos[1], m.rot[1])) return false;
  return true;
}

void Annealer::revert(const Move& m) {
  for (int k = m.n - 1; k >= 0; --k) {
    pl_.pos[z(m.part[z(k)])] = m.old_pos[z(k)];
    pl_.rot[z(m.part[z(k)])] = m.old_rot[z(k)];
  }
  if (beta_ > 0)
    for (std::size_t k : touched_) demand_[k] = saved_[k];
  touched_.clear();
  for (const auto& [n, old] : side_saved_) side_cnt_[z(n)] = old;
  side_saved_.clear();
}

void Annealer::commit(const Move& m) {
  for (int k = 0; k < m.n; ++k) L_.insert(m.part[z(k)], m.pos[z(k)], m.rot[z(k)]);
  for (std::size_t k = 0; k < nets_.size(); ++k) {
    const int n = nets_[k];
    whp_ += p_.nets[z(n)].weight * (new_hp_[k] - hp_[z(n)]);
    hp_[z(n)] = new_hp_[k];
  }
  if (alpha_ > 0 && !cnets_.empty()) {
    if (last_used_diff_) {
      for (int id : old_diff_ids_) {
        const int n = a_segs_[z(id_to_pos_[z(id)])].net;
        remove_seg(id);
        auto& ids = net_ids_[z(n)];
        for (std::size_t i = 0; i < ids.size(); ++i) {
          if (ids[i] == id) {
            ids[i] = ids.back();
            ids.pop_back();
            break;
          }
        }
      }
      for (const GridSeg& s : new_diff_segs_) insert_seg(s.net, s);
    } else {
      for (std::size_t k = 0; k < cnets_.size(); ++k) {
        remove_segs(cnets_[k]);
        insert_segs(cnets_[k], new_segs_[k]);
      }
    }
    cross_ += dcross_;
  }
  if (beta_ > 0) {
    for (std::size_t k = 0; k < nets_.size(); ++k)
      if (rudy_net(p_, nets_[k])) nbox_[z(nets_[k])] = new_box_[k];
    ovf_ += dovf_;
  }
  touched_.clear();
  vias_ += dvia_;
  side_saved_.clear();
}

namespace {
constexpr Coord kRelLim = 1'000'000'000LL;

inline bool in_rel_range(Coord v, Coord origin) { return v > origin - kRelLim && v < origin + kRelLim; }

inline std::int32_t to_rel_i32(Coord v, Coord origin) {
  if (v <= origin - kRelLim) return -1'000'000'000;
  if (v >= origin + kRelLim) return 1'000'000'000;
  return static_cast<std::int32_t>(v - origin);
}

inline bool fast_proper_cross(const GridSeg& s, const GridSeg& t) {
  if (s.x1 < t.x0 || t.x1 < s.x0 || s.y1 < t.y0 || t.y1 < s.y0) return false;
  const Coord sx = s.bx - s.ax, sy = s.y1 - s.y0;
  const Coord tx = t.bx - t.ax, ty = t.y1 - t.y0;
  const std::uint64_t bound = static_cast<std::uint64_t>(s.x1 - s.x0) | static_cast<std::uint64_t>(sy) |
                              static_cast<std::uint64_t>(t.x1 - t.x0) | static_cast<std::uint64_t>(ty);
  if (bound < (std::uint64_t{1} << 30)) {
    const std::int64_t o1 = sx * (t.y0 - s.y0) - sy * (t.ax - s.ax);
    const std::int64_t o2 = sx * (t.y1 - s.y0) - sy * (t.bx - s.ax);
    if (o1 == 0 || o2 == 0 || (o1 ^ o2) >= 0) return false;
    const std::int64_t o3 = tx * (s.y0 - t.y0) - ty * (s.ax - t.ax);
    const std::int64_t o4 = tx * (s.y1 - t.y0) - ty * (s.bx - t.ax);
    return o3 != 0 && o4 != 0 && (o3 ^ o4) < 0;
  }
  const geom::i128 o1 = static_cast<geom::i128>(sx) * (t.y0 - s.y0) - static_cast<geom::i128>(sy) * (t.ax - s.ax);
  const geom::i128 o2 = static_cast<geom::i128>(sx) * (t.y1 - s.y0) - static_cast<geom::i128>(sy) * (t.bx - s.ax);
  if (!((o1 > 0 && o2 < 0) || (o1 < 0 && o2 > 0))) return false;
  const geom::i128 o3 = static_cast<geom::i128>(tx) * (s.y0 - t.y0) - static_cast<geom::i128>(ty) * (s.ax - t.ax);
  const geom::i128 o4 = static_cast<geom::i128>(tx) * (s.y1 - t.y0) - static_cast<geom::i128>(ty) * (s.bx - t.ax);
  return (o3 > 0 && o4 < 0) || (o3 < 0 && o4 > 0);
}

inline std::int64_t scan_soa_cross(const GridSeg& s, std::int32_t rx0, std::int32_t ry0, std::int32_t rx1, std::int32_t ry1,
                                   std::int32_t sax, std::int32_t sbx, bool use_orient_filter,
                                   const std::int32_t* x0, const std::int32_t* y0, const std::int32_t* x1, const std::int32_t* y1,
                                   const std::int32_t* a_ax, const std::int32_t* a_bx, const std::int32_t* net, const GridSeg* segs,
                                   std::size_t begin, std::size_t end) {
  const std::int32_t snet = s.net;
  std::int64_t c = 0;
#if defined(__AVX2__)
  const __m256i v_rx0 = _mm256_set1_epi32(rx0);
  const __m256i v_ry0 = _mm256_set1_epi32(ry0);
  const __m256i v_rx1 = _mm256_set1_epi32(rx1);
  const __m256i v_ry1 = _mm256_set1_epi32(ry1);
  const __m256i v_net = _mm256_set1_epi32(snet);
  const __m256i v_sax = _mm256_set1_epi32(sax);
  const __m256i v_say = v_ry0;
  const __m256 v_sdx = _mm256_set1_ps(static_cast<float>(sbx - sax));
  const __m256 v_sdy = _mm256_set1_ps(static_cast<float>(ry1 - ry0));
  const __m256 v_eps = _mm256_set1_ps(1e-5f);
  const __m256 v_one = _mm256_set1_ps(1.0f);
  const __m256 v_abs = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
  const __m256 v_zero = _mm256_setzero_ps();
  for (std::size_t i = begin; i < end; i += 8) {
    const __m256i tx0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(x0 + i));
    const __m256i tx1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(x1 + i));
    const __m256i ty0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(y0 + i));
    const __m256i ty1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(y1 + i));
    const __m256i tnt = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(net + i));
    __m256i rej = _mm256_or_si256(_mm256_cmpgt_epi32(tx0, v_rx1), _mm256_cmpgt_epi32(v_rx0, tx1));
    rej = _mm256_or_si256(rej, _mm256_or_si256(_mm256_cmpgt_epi32(ty0, v_ry1), _mm256_cmpgt_epi32(v_ry0, ty1)));
    rej = _mm256_or_si256(rej, _mm256_cmpeq_epi32(tnt, v_net));
    unsigned mask = static_cast<unsigned>(~_mm256_movemask_ps(_mm256_castsi256_ps(rej))) & 0xFFu;
    if (!mask) continue;
    if (use_orient_filter && (mask & (mask - 1))) {
      // Conservative error-bounded float orientation filter: eliminates lanes whose endpoints lie strictly
      // on the same side of line s (exact integer fast_proper_cross verifies every remaining candidate).
      const __m256i tax = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a_ax + i));
      const __m256i tbx = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a_bx + i));
      const __m256 p1a = _mm256_mul_ps(v_sdx, _mm256_cvtepi32_ps(_mm256_sub_epi32(ty0, v_say)));
      const __m256 p1b = _mm256_mul_ps(v_sdy, _mm256_cvtepi32_ps(_mm256_sub_epi32(tax, v_sax)));
      const __m256 o1 = _mm256_sub_ps(p1a, p1b);
      const __m256 e1 = _mm256_add_ps(_mm256_mul_ps(_mm256_add_ps(_mm256_and_ps(p1a, v_abs), _mm256_and_ps(p1b, v_abs)), v_eps), v_one);
      const __m256 p2a = _mm256_mul_ps(v_sdx, _mm256_cvtepi32_ps(_mm256_sub_epi32(ty1, v_say)));
      const __m256 p2b = _mm256_mul_ps(v_sdy, _mm256_cvtepi32_ps(_mm256_sub_epi32(tbx, v_sax)));
      const __m256 o2 = _mm256_sub_ps(p2a, p2b);
      const __m256 e2 = _mm256_add_ps(_mm256_mul_ps(_mm256_add_ps(_mm256_and_ps(p2a, v_abs), _mm256_and_ps(p2b, v_abs)), v_eps), v_one);
      const __m256 pos = _mm256_and_ps(_mm256_cmp_ps(o1, e1, _CMP_GT_OQ), _mm256_cmp_ps(o2, e2, _CMP_GT_OQ));
      const __m256 neg = _mm256_and_ps(_mm256_cmp_ps(o1, _mm256_sub_ps(v_zero, e1), _CMP_LT_OQ),
                                       _mm256_cmp_ps(o2, _mm256_sub_ps(v_zero, e2), _CMP_LT_OQ));
      mask &= ~static_cast<unsigned>(_mm256_movemask_ps(_mm256_or_ps(pos, neg)));
    }
    while (mask) {
      const unsigned lane = static_cast<unsigned>(std::countr_zero(mask));
      mask &= mask - 1;
      if (fast_proper_cross(s, segs[i + lane])) ++c;
    }
  }
#else
  (void)sax;
  (void)sbx;
  (void)use_orient_filter;
  (void)a_ax;
  (void)a_bx;
  for (std::size_t i = begin; i < end; ++i) {
    if (x0[i] <= rx1 && x1[i] >= rx0 && y0[i] <= ry1 && y1[i] >= ry0 && net[i] != snet)
      if (fast_proper_cross(s, segs[i])) ++c;
  }
#endif
  return c;
}
}  // namespace

void Annealer::mst_of(int n, std::vector<GridSeg>& out) {
  out.clear();
  const auto& pins = p_.nets[z(n)].pins;
  if (pins.size() == 2) {
    out.push_back(GridSeg::from(Seg{pl_.pin(p_, pins[0]), pl_.pin(p_, pins[1]), n}));
    return;
  }
  pts_.clear();
  for (int pi : pins) pts_.push_back(pl_.pin(p_, pi));
  tmp_segs_.clear();
  net_mst(pts_, n, tmp_segs_);
  out.reserve(tmp_segs_.size());
  for (const Seg& s : tmp_segs_) out.push_back(GridSeg::from(s));
}

int Annealer::insert_seg(int n, const GridSeg& s) {
  int id;
  if (!free_.empty()) {
    id = free_.back();
    free_.pop_back();
  } else {
    id = static_cast<int>(id_to_pos_.size());
    id_to_pos_.push_back(-1);
  }
  const std::size_t pos = active_n_++;
  if (active_n_ + 8 > ax0_.size()) {
    const std::size_t ncap = std::max<std::size_t>(active_n_ + 16, ax0_.size() * 2);
    ax0_.resize(ncap, INT32_MAX);
    ay0_.resize(ncap, 0);
    ax1_.resize(ncap, 0);
    ay1_.resize(ncap, 0);
    a_ax_.resize(ncap, 0);
    a_bx_.resize(ncap, 0);
    anet_.resize(ncap, -1);
    a_segs_.resize(ncap);
    pos_to_id_.resize(ncap, -1);
  }
  if (!in_rel_range(s.x0, gox_) || !in_rel_range(s.x1, gox_) || !in_rel_range(s.y0, goy_) || !in_rel_range(s.y1, goy_)) exact_rel_ = false;
  id_to_pos_[z(id)] = static_cast<int>(pos);
  pos_to_id_[pos] = id;
  a_segs_[pos] = s;
  ax0_[pos] = to_rel_i32(s.x0, gox_);
  ay0_[pos] = to_rel_i32(s.y0, goy_);
  ax1_[pos] = to_rel_i32(s.x1, gox_);
  ay1_[pos] = to_rel_i32(s.y1, goy_);
  a_ax_[pos] = to_rel_i32(s.ax, gox_);
  a_bx_[pos] = to_rel_i32(s.bx, gox_);
  anet_[pos] = s.net;
  net_ids_[z(n)].push_back(id);
  return id;
}

void Annealer::insert_segs(int n, const std::vector<GridSeg>& segs) {
  for (const GridSeg& s : segs) insert_seg(n, s);
}

void Annealer::remove_seg(int id) {
  const std::size_t pos = z(id_to_pos_[z(id)]);
  const std::size_t last = --active_n_;
  if (pos != last) {
    const int moved_id = pos_to_id_[last];
    pos_to_id_[pos] = moved_id;
    id_to_pos_[z(moved_id)] = static_cast<int>(pos);
    a_segs_[pos] = a_segs_[last];
    ax0_[pos] = ax0_[last];
    ay0_[pos] = ay0_[last];
    ax1_[pos] = ax1_[last];
    ay1_[pos] = ay1_[last];
    a_ax_[pos] = a_ax_[last];
    a_bx_[pos] = a_bx_[last];
    anet_[pos] = anet_[last];
  }
  ax0_[last] = INT32_MAX;
  id_to_pos_[z(id)] = -1;
  free_.push_back(id);
}

void Annealer::remove_segs(int n) {
  for (int id : net_ids_[z(n)]) remove_seg(id);
  net_ids_[z(n)].clear();
}

// Crossings of s with all unmasked active segments in the SoA from other nets.
std::int64_t Annealer::soa_cross(const GridSeg& s) const {
  if (active_n_ == 0) return 0;
  const bool use_of = exact_rel_ && in_rel_range(s.x0, gox_) && in_rel_range(s.x1, gox_) && in_rel_range(s.y0, goy_) && in_rel_range(s.y1, goy_);
  return scan_soa_cross(s, to_rel_i32(s.x0, gox_), to_rel_i32(s.y0, goy_), to_rel_i32(s.x1, gox_), to_rel_i32(s.y1, goy_),
                        to_rel_i32(s.ax, gox_), to_rel_i32(s.bx, gox_), use_of,
                        ax0_.data(), ay0_.data(), ax1_.data(), ay1_.data(), a_ax_.data(), a_bx_.data(), anet_.data(), a_segs_.data(), 0, active_n_);
}

std::int64_t Annealer::within_flat(const std::vector<GridSeg>& segs) const {
  const std::size_t n = segs.size();
  if (n < 16) {
    std::int64_t c = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const GridSeg& s = segs[i];
      const int snet = s.net;
      for (std::size_t j = i + 1; j < n; ++j) {
        const GridSeg& t = segs[j];
        if (t.net != snet && fast_proper_cross(s, t)) ++c;
      }
    }
    return c;
  }
  const std::size_t padded = n + 8;
  wx0_.resize(padded);
  wy0_.resize(padded);
  wx1_.resize(padded);
  wy1_.resize(padded);
  w_ax_.resize(padded);
  w_bx_.resize(padded);
  wnet_.resize(padded);
  bool all_rel = true;
  for (std::size_t i = 0; i < n; ++i) {
    const GridSeg& s = segs[i];
    if (!in_rel_range(s.x0, gox_) || !in_rel_range(s.x1, gox_) || !in_rel_range(s.y0, goy_) || !in_rel_range(s.y1, goy_)) all_rel = false;
    wx0_[i] = to_rel_i32(s.x0, gox_);
    wy0_[i] = to_rel_i32(s.y0, goy_);
    wx1_[i] = to_rel_i32(s.x1, gox_);
    wy1_[i] = to_rel_i32(s.y1, goy_);
    w_ax_[i] = to_rel_i32(s.ax, gox_);
    w_bx_[i] = to_rel_i32(s.bx, gox_);
    wnet_[i] = s.net;
  }
  for (std::size_t i = n; i < padded; ++i) wx0_[i] = INT32_MAX;
  std::int64_t c = 0;
  for (std::size_t i = 0; i + 1 < n; ++i) {
    c += scan_soa_cross(segs[i], wx0_[i], wy0_[i], wx1_[i], wy1_[i], w_ax_[i], w_bx_[i], all_rel,
                        wx0_.data(), wy0_.data(), wx1_.data(), wy1_.data(), w_ax_.data(), w_bx_.data(), wnet_.data(), segs.data(), i + 1, n);
  }
  return c;
}

std::int64_t Annealer::within(const std::vector<std::vector<GridSeg>>& sets, std::size_t count) const {
  within_boxes_.resize(count);
  for (std::size_t a = 0; a < count; ++a) {
    const auto& sa = sets[a];
    if (sa.empty()) {
      within_boxes_[a] = Box{};
      continue;
    }
    Coord x0 = sa[0].x0, y0 = sa[0].y0, x1 = sa[0].x1, y1 = sa[0].y1;
    for (std::size_t i = 1; i < sa.size(); ++i) {
      if (sa[i].x0 < x0) x0 = sa[i].x0;
      if (sa[i].y0 < y0) y0 = sa[i].y0;
      if (sa[i].x1 > x1) x1 = sa[i].x1;
      if (sa[i].y1 > y1) y1 = sa[i].y1;
    }
    within_boxes_[a] = Box{x0, y0, x1, y1};
  }
  std::int64_t c = 0;
  for (std::size_t a = 0; a < count; ++a) {
    const auto& sa = sets[a];
    if (sa.empty()) continue;
    const Box& ba = within_boxes_[a];
    for (std::size_t b = a + 1; b < count; ++b) {
      const auto& sb = sets[b];
      if (sb.empty()) continue;
      const Box& bb = within_boxes_[b];
      if (ba.x1 < bb.x0 || bb.x1 < ba.x0 || ba.y1 < bb.y0 || bb.y1 < ba.y0) continue;
      for (const GridSeg& s : sa) {
        if (s.x1 < bb.x0 || bb.x1 < s.x0 || s.y1 < bb.y0 || bb.y1 < s.y0) continue;
        for (const GridSeg& t : sb)
          if (fast_proper_cross(s, t)) ++c;
      }
    }
  }
  return c;
}

void finish_result(const Problem& p, const AnnealOptions& o, AnnealResult& res) {
  res.whpwl = weighted_hpwl(p, res.pl);
  res.crossings = count_crossings(p, res.pl);
  if (o.beta_congestion > 0) {
    const CongestionMap m = o.congestion ? *o.congestion : make_congestion_map(p);
    res.overflow = rudy_overflow(p, res.pl, m);
  }
}

}  // namespace detail

std::int64_t anneal_cost(const Problem& p, const Placement& pl, double alpha_cross_mm, double beta, const CongestionMap* m, double via_mm) {
  const std::int64_t a = detail::alpha_units(alpha_cross_mm);
  const std::int64_t b = detail::beta_units(beta);
  std::int64_t c = weighted_hpwl(p, pl) + (a > 0 ? a * count_crossings(p, pl) : 0);
  if (b > 0) c += b * rudy_overflow(p, pl, m ? *m : make_congestion_map(p));
  if (via_mm > 0) c += detail::via_units(via_mm) * side_vias(p, pl, true);
  return c;
}

AnnealResult anneal(const Problem& p, const Placement& start, const AnnealOptions& o) {
  const auto pn = part_nets(p);
  const std::uint64_t moves = std::max<std::uint64_t>(20'000, static_cast<std::uint64_t>(o.effort * 4000.0 * p.movable_count()));
  if (o.tempering && o.runs >= 2) return detail::anneal_tempering(p, pn, start, o, moves);
  AnnealResult res;
  const int runs = std::max(1, o.runs);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<long>(o.time_limit_s * 1000));
  std::vector<std::unique_ptr<detail::Annealer>> an(z(runs));
  auto work = [&](int r) {
    an[z(r)] = std::make_unique<detail::Annealer>(p, pn, start, o, r);
    an[z(r)]->run(moves, deadline, o.time_limit_s > 0);
  };
  const int threads = std::clamp(o.threads, 1, runs);
  std::vector<std::thread> pool;
  for (int t = 0; t < threads; ++t)
    pool.emplace_back([&, t] {
      for (int r = t; r < runs; r += threads) work(r);
    });
  for (auto& th : pool) th.join();
  for (int r = 0; r < runs; ++r) {
    const auto& a = *an[z(r)];
    res.run_costs.push_back(a.best_cost());
    res.moves += a.moves();
    res.accepted += a.accepted();
    res.illegal += a.illegal();
    res.lns_tried += a.lns_tried();
    res.lns_improved += a.lns_improved();
    res.time_limited |= a.time_limited();
    if (res.best_run < 0 || a.best_cost() < res.cost) {
      res.best_run = r;
      res.cost = a.best_cost();
    }
  }
  const auto& best = *an[z(res.best_run)];
  res.pl = best.best();
  res.start_cost = best.start_cost();
  res.trace = best.trace();
  res.trace_t = best.trace_t();
  detail::finish_result(p, o, res);
  return res;
}

}  // namespace tmk::place
