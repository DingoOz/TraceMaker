// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <bit>
#include <climits>
#include <cstring>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#include "gpu/field.hpp"

namespace tmk::gpu {
namespace {

// One sweep along all lines of a direction (dx, dy) in one orientation: d[next] = min(d[next], d[cur] + cost).
// The line-by-line reference; field_cpu sweeps the same lines a row at a time and skips the rows that cannot change.
bool sweep(const FieldProblem& p, std::int32_t* d, int layer, int dx, int dy, std::int32_t cost) {
  bool changed = false;
  const int w = p.w, h = p.h;
  const std::uint8_t* pass = p.pass + static_cast<std::size_t>(layer) * static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  std::int32_t* dl = d + static_cast<std::size_t>(layer) * static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  // Enumerate line starts so that every cell is visited once in sweep order.
  auto relax_line = [&](int x, int y) {
    std::int32_t prev = kFieldInf;
    while (x >= 0 && y >= 0 && x < w && y < h) {
      const std::size_t i = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x);
      if (!pass[i]) {
        prev = kFieldInf;
      } else {
        if (prev < kFieldInf && prev + cost < dl[i]) {
          dl[i] = prev + cost;
          changed = true;
        }
        prev = dl[i];
      }
      x += dx;
      y += dy;
    }
  };
  if (dy == 0) {  // rows
    for (int y = 0; y < h; ++y) relax_line(dx > 0 ? 0 : w - 1, y);
  } else if (dx == 0) {  // columns
    for (int x = 0; x < w; ++x) relax_line(x, dy > 0 ? 0 : h - 1);
  } else {  // diagonals: start on the two edges the direction comes from
    const int sx = dx > 0 ? 0 : w - 1, sy = dy > 0 ? 0 : h - 1;
    for (int x = 0; x < w; ++x) relax_line(x, sy);
    for (int y = 0; y < h; ++y)
      if (y != sy) relax_line(sx, y);
  }
  return changed;
}

bool via_relax(const FieldProblem& p, std::int32_t* d) {
  bool changed = false;
  const std::size_t n = static_cast<std::size_t>(p.w) * static_cast<std::size_t>(p.h);
  for (std::size_t i = 0; i < n; ++i) {
    if (!p.via_pass[i]) continue;
    std::int32_t best = kFieldInf;
    for (int l = 0; l < p.layers; ++l) best = std::min(best, d[static_cast<std::size_t>(l) * n + i]);
    if (best >= kFieldInf) continue;
    for (int l = 0; l < p.layers; ++l) {
      std::int32_t& v = d[static_cast<std::size_t>(l) * n + i];
      if (p.pass[static_cast<std::size_t>(l) * n + i] && best + p.via < v) {
        v = best + p.via;
        changed = true;
      }
    }
  }
  return changed;
}

#if defined(__AVX2__)
// True iff none of the 8 bytes in `w` is zero (exact SWAR test for any byte values).
inline bool all_nonzero8_word(std::uint64_t w) noexcept {
  return (((w - 0x0101010101010101ull) & ~w) & 0x8080808080808080ull) == 0;
}

// Exact 8-lane AVX2 left-to-right prefix-min for cr[k] = min(cr[k], cr[k-1] + step) when all 8 cells are passable.
// Stores conditionally only when any lane strictly improves, updating prev, h_first, and h_last identically to scalar.
inline void horiz_fwd_avx2_8(std::int32_t* cr, int bx, std::int32_t step, const __m256i v_ramp, const __m256i v_max,
                             std::int32_t& prev, int& h_first, int& h_last) noexcept {
  const __m256i v_old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cr + bx));
  __m256i a = _mm256_sub_epi32(v_old, v_ramp);
  const __m256i s1 = _mm256_blend_epi32(_mm256_slli_si256(a, 4), v_max, 0x11);
  a = _mm256_min_epi32(a, s1);
  const __m256i s2 = _mm256_blend_epi32(_mm256_slli_si256(a, 8), v_max, 0x33);
  a = _mm256_min_epi32(a, s2);
  a = _mm256_min_epi32(a, _mm256_set1_epi32(prev + step));
  __m256i p3 = _mm256_permute2x128_si256(a, a, 0x00);
  p3 = _mm256_shuffle_epi32(p3, _MM_SHUFFLE(3, 3, 3, 3));
  a = _mm256_blend_epi32(a, _mm256_min_epi32(a, p3), 0xF0);
  const __m256i v_new = _mm256_add_epi32(a, v_ramp);
  const int cm = _mm256_movemask_epi8(_mm256_cmpgt_epi32(v_old, v_new));
  if (cm) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(cr + bx), v_new);
    const unsigned um = static_cast<unsigned>(cm);
    const int fl = std::countr_zero(um) >> 2;
    const int ll = (31 - std::countl_zero(um)) >> 2;
    if (bx + fl < h_first) h_first = bx + fl;
    h_last = bx + ll;
  }
  prev = _mm256_extract_epi32(v_new, 7);
}

// Exact 8-lane AVX2 right-to-left prefix-min for cr[k] = min(cr[k], cr[k+1] + step) on [bs..bs+7] when all 8 are passable.
inline void horiz_rev_avx2_8(std::int32_t* cr, int bs, std::int32_t step, const __m256i v_ramp_rev, const __m256i v_max,
                             std::int32_t& prev, int& h_first, int& h_last) noexcept {
  const __m256i v_old = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(cr + bs));
  __m256i a = _mm256_sub_epi32(v_old, v_ramp_rev);
  const __m256i s1 = _mm256_blend_epi32(_mm256_srli_si256(a, 4), v_max, 0x88);
  a = _mm256_min_epi32(a, s1);
  const __m256i s2 = _mm256_blend_epi32(_mm256_srli_si256(a, 8), v_max, 0xCC);
  a = _mm256_min_epi32(a, s2);
  a = _mm256_min_epi32(a, _mm256_set1_epi32(prev + step));
  __m256i p4 = _mm256_permute2x128_si256(a, a, 0x11);
  p4 = _mm256_shuffle_epi32(p4, _MM_SHUFFLE(0, 0, 0, 0));
  a = _mm256_blend_epi32(_mm256_min_epi32(a, p4), a, 0xF0);
  const __m256i v_new = _mm256_add_epi32(a, v_ramp_rev);
  const int cm = _mm256_movemask_epi8(_mm256_cmpgt_epi32(v_old, v_new));
  if (cm) {
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(cr + bs), v_new);
    const unsigned um = static_cast<unsigned>(cm);
    const int fl = std::countr_zero(um) >> 2;
    const int ll = (31 - std::countl_zero(um)) >> 2;
    h_first = bs + fl;
    if (bs + ll > h_last) h_last = bs + ll;
  }
  prev = _mm256_cvtsi256_si32(v_new);
}
#endif

}  // namespace

namespace {
template <class Sweep, class Via>
int field_rounds(const FieldProblem& p, std::vector<std::int32_t>& out, Sweep&& sweep_dir, Via&& via_dir) {
  const std::size_t n = static_cast<std::size_t>(p.w) * static_cast<std::size_t>(p.h);
  out.assign(n * static_cast<std::size_t>(p.layers), kFieldInf);
  for (std::size_t i = 0; i < out.size(); ++i)
    if (p.target[i]) out[i] = 0;
  static const int dirs[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1}};
  int rounds = 0;
  for (bool changed = true; changed;) {
    changed = false;
    ++rounds;
    for (int l = 0; l < p.layers; ++l)
      for (const auto& dd : dirs) changed |= sweep_dir(p, out.data(), l, dd[0], dd[1], (dd[0] && dd[1]) ? p.diag : p.step);
    if (p.layers > 1) changed |= via_dir(p, out.data());
  }
  return rounds;
}
}  // namespace

// Rows that cannot change are skipped (doc 05 §83, M23 E5). Along a row, a step depends on the row alone: if the row has not changed
// since the same sweep (layer, direction) last processed it, the step finds nothing to improve. Across rows, row y is relaxed from the
// row before it on the line: values only fall, so after a step row y stays at most that row's values plus the cost, and the step can
// improve something only if the row before changed since. The via step redoes a row when any layer of it changed. Every skipped step is one that would have changed nothing, so the field, each
// sweep's change flag and the round count are the line-by-line reference's (tests/test_gpu.cpp). In the later rounds the changes
// are local (round obstacles), and most rows are skipped.
int field_cpu(const FieldProblem& p, std::vector<std::int32_t>& out) {
  const int w = p.w, h = p.h, L = p.layers;
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  out.assign(n * static_cast<std::size_t>(L), kFieldInf);
  for (std::size_t i = 0; i < out.size(); ++i)
    if (p.target[i]) out[i] = 0;
  if (w <= 0 || h <= 0 || L <= 0) return 1;
  static const int dirs[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1}};
  const auto H = static_cast<std::size_t>(h);
  std::vector<std::int64_t> changed_at(static_cast<std::size_t>(L) * H, 0);    // tick of the row's last change (0: the targets)
  std::vector<std::int64_t> swept_at(static_cast<std::size_t>(L) * 8 * H, -1);  // tick at which (layer, direction) last processed it
  std::vector<std::int64_t> via_at(H, -1);                                     // tick at which the via step last processed the row
  std::vector<std::int32_t> best(static_cast<std::size_t>(w));
  std::int64_t tick = 0;
  int rounds = 0;
  for (bool changed = true; changed;) {
    changed = false;
    ++rounds;
    for (int l = 0; l < L; ++l) {
      std::int32_t* dl = out.data() + static_cast<std::size_t>(l) * n;
      const std::uint8_t* pass = p.pass + static_cast<std::size_t>(l) * n;
      std::int64_t* ch = changed_at.data() + static_cast<std::size_t>(l) * H;
      for (int k = 0; k < 8; ++k) {
        const int dx = dirs[k][0], dy = dirs[k][1];
        const std::int32_t cost = (dx && dy) ? p.diag : p.step;
        std::int64_t* sw = swept_at.data() + (static_cast<std::size_t>(l) * 8 + static_cast<std::size_t>(k)) * H;
        ++tick;
        if (dy == 0) {  // along rows: a row depends on itself only
          for (int y = 0; y < h; ++y) {
            if (ch[y] <= sw[y]) continue;
            sw[y] = tick;
            std::int32_t* row = dl + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            const std::uint8_t* pr = pass + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            std::int32_t prev = kFieldInf;
            bool row_changed = false;
            for (int x = dx > 0 ? 0 : w - 1; x >= 0 && x < w; x += dx) {
              if (!pr[x]) {
                prev = kFieldInf;
                continue;
              }
              if (prev + cost < row[x]) {
                row[x] = prev + cost;
                row_changed = true;
              }
              prev = row[x];
            }
            if (row_changed) ch[y] = tick, changed = true;
          }
          continue;
        }
        // Across rows (as sweep_rows): row y from row y - dy, in the sweep's row order.
        const int x0 = dx > 0 ? 1 : 0, x1 = dx < 0 ? w - 1 : w;
        for (int y = dy > 0 ? 1 : h - 2; y >= 0 && y < h; y += dy) {
          if (ch[y - dy] <= sw[y]) continue;  // row y only fell since: still at most prev + cost wherever it was
          sw[y] = tick;
          std::int32_t* row = dl + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
          const std::int32_t* prev = dl + static_cast<std::size_t>(y - dy) * static_cast<std::size_t>(w);
          const std::uint8_t* pr = pass + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
          const std::uint8_t* pp = pass + static_cast<std::size_t>(y - dy) * static_cast<std::size_t>(w);
          int row_changed = 0;
          for (int x = x0; x < x1; ++x) {
            const std::int32_t c = prev[x - dx] + cost;
            const int better = static_cast<int>(pr[x] != 0) & static_cast<int>(pp[x - dx] != 0) & static_cast<int>(c < row[x]);
            row[x] = better ? c : row[x];
            row_changed |= better;
          }
          if (row_changed) ch[y] = tick, changed = true;
        }
      }
    }
    if (L > 1) {  // via step (as via_relax_rows), a row at a time: the row on every layer
      ++tick;
      for (int y = 0; y < h; ++y) {
        bool dirty = false;
        for (int l = 0; l < L && !dirty; ++l) dirty = changed_at[static_cast<std::size_t>(l) * H + static_cast<std::size_t>(y)] > via_at[static_cast<std::size_t>(y)];
        if (!dirty) continue;
        via_at[static_cast<std::size_t>(y)] = tick;
        const std::size_t r0 = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        std::copy(out.begin() + static_cast<std::ptrdiff_t>(r0), out.begin() + static_cast<std::ptrdiff_t>(r0 + static_cast<std::size_t>(w)), best.begin());
        for (int l = 1; l < L; ++l) {
          const std::int32_t* dl = out.data() + static_cast<std::size_t>(l) * n + r0;
          for (int x = 0; x < w; ++x) best[static_cast<std::size_t>(x)] = std::min(best[static_cast<std::size_t>(x)], dl[x]);
        }
        const std::uint8_t* vp = p.via_pass + r0;
        for (int l = 0; l < L; ++l) {
          std::int32_t* dl = out.data() + static_cast<std::size_t>(l) * n + r0;
          const std::uint8_t* pl = p.pass + static_cast<std::size_t>(l) * n + r0;
          int row_changed = 0;
          for (int x = 0; x < w; ++x) {
            const std::int32_t c = best[static_cast<std::size_t>(x)] + p.via;
            const int better = static_cast<int>(vp[x] != 0) & static_cast<int>(pl[x] != 0) & static_cast<int>(c < dl[x]);
            dl[x] = better ? c : dl[x];
            row_changed |= better;
          }
          if (row_changed) changed_at[static_cast<std::size_t>(l) * H + static_cast<std::size_t>(y)] = tick, changed = true;
        }
      }
    }
  }
  return rounds;
}

int field_cpu_reference(const FieldProblem& p, std::vector<std::int32_t>& out) { return field_rounds(p, out, sweep, via_relax); }

#if defined(_MSC_VER)
#define TM_RESTRICT __restrict
#else
#define TM_RESTRICT __restrict__
#endif

int field_cpu_fast(const FieldProblem& p, std::vector<std::int32_t>& out) {
  const int w = p.w, h = p.h, L = p.layers;
  const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
  const std::size_t total = n * static_cast<std::size_t>(L);
  out.resize(total);
  {
    std::int32_t* TM_RESTRICT od = out.data();
    for (std::size_t i = 0; i < total; ++i) od[i] = kFieldInf;
  }
  if (w <= 0 || h <= 0 || L <= 0) return 0;
  const auto H = static_cast<std::size_t>(h);
  struct FastScratch {
    std::vector<std::size_t> blocked_targets;
    std::vector<int> row_lo, row_hi, via_lo, via_hi;
    std::vector<std::int32_t> best;
  };
  static thread_local FastScratch sc;
  auto& blocked_targets = sc.blocked_targets;
  blocked_targets.clear();
  // Per-row dirty column spans [lo, hi] (empty when lo > hi) restrict both vertical/diagonal sweeps,
  // horizontal early-exit scans, and via relaxation to columns that can actually change.
  auto& row_lo = sc.row_lo;
  auto& row_hi = sc.row_hi;
  auto& via_lo = sc.via_lo;
  auto& via_hi = sc.via_hi;
  row_lo.assign(static_cast<std::size_t>(L) * H, w);
  row_hi.assign(static_cast<std::size_t>(L) * H, -1);
  via_lo.assign(H, w);
  via_hi.assign(H, -1);
  bool any_via_dirty = false;
  for (int l = 0; l < L; ++l) {
    const std::size_t loff = static_cast<std::size_t>(l) * n;
    for (int y = 0; y < h; ++y) {
      const std::size_t roff = loff + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
      const std::uint8_t* TM_RESTRICT trow = p.target + roff;
      const std::uint8_t* TM_RESTRICT prow = p.pass + roff;
      std::int32_t* TM_RESTRICT orow = out.data() + roff;
      int tlo = w, thi = -1;
      int x = 0;
      for (; x + 8 <= w; x += 8) {
        std::uint64_t word;
        std::memcpy(&word, trow + x, 8);
        if (word == 0) continue;
        for (int k = 0; k < 8; ++k) {
          if (trow[x + k]) {
            const int cx = x + k;
            if (cx < tlo) tlo = cx;
            thi = cx;
            if (prow[cx]) orow[cx] = 0;
            else blocked_targets.push_back(roff + static_cast<std::size_t>(cx));
          }
        }
      }
      for (; x < w; ++x) {
        if (trow[x]) {
          if (x < tlo) tlo = x;
          thi = x;
          if (prow[x]) orow[x] = 0;
          else blocked_targets.push_back(roff + static_cast<std::size_t>(x));
        }
      }
      if (tlo <= thi) {
        const std::size_t ry = static_cast<std::size_t>(l) * H + static_cast<std::size_t>(y);
        row_lo[ry] = tlo;
        row_hi[ry] = thi;
        const auto uy = static_cast<std::size_t>(y);
        if (tlo < via_lo[uy]) via_lo[uy] = tlo;
        if (thi > via_hi[uy]) via_hi[uy] = thi;
        any_via_dirty = true;
      }
    }
  }
  const std::int32_t step = std::min(p.step, kFieldInf);
  const std::int32_t diag = std::min(p.diag, kFieldInf);
  const std::int32_t via = std::min(p.via, kFieldInf);
#if defined(__AVX2__)
  const bool use_avx2_horiz = (step >= 0 && step <= 100'000'000);
  const __m256i v_ramp_fwd = _mm256_setr_epi32(0, step, 2 * step, 3 * step, 4 * step, 5 * step, 6 * step, 7 * step);
  const __m256i v_ramp_rev = _mm256_setr_epi32(7 * step, 6 * step, 5 * step, 4 * step, 3 * step, 2 * step, step, 0);
  const __m256i v_i32_max = _mm256_set1_epi32(INT32_MAX);
#endif
  auto any_nonzero32 = [](const std::uint8_t* ptr) noexcept -> bool {
    std::uint64_t w0, w1, w2, w3;
    std::memcpy(&w0, ptr, 8);
    std::memcpy(&w1, ptr + 8, 8);
    std::memcpy(&w2, ptr + 16, 8);
    std::memcpy(&w3, ptr + 24, 8);
    return (w0 | w1 | w2 | w3) != 0;
  };
  int rounds = 0;
  for (bool any_changed = true; any_changed;) {
    any_changed = false;
    ++rounds;
    for (int l = 0; l < L; ++l) {
      std::int32_t* TM_RESTRICT dl = out.data() + static_cast<std::size_t>(l) * n;
      const std::uint8_t* TM_RESTRICT pass = p.pass + static_cast<std::size_t>(l) * n;
      int* rlo = row_lo.data() + static_cast<std::size_t>(l) * H;
      int* rhi = row_hi.data() + static_cast<std::size_t>(l) * H;
      // Pass 1: top-to-bottom, left-to-right (W, NW, N, NE).
      int prev_lo = w, prev_hi = -1;
      for (int y = 0; y < h; ++y) {
        const int cur_lo = rlo[y], cur_hi = rhi[y];
        if (cur_lo > cur_hi && prev_lo > prev_hi) {
          prev_lo = w;
          prev_hi = -1;
          continue;
        }
        std::int32_t* TM_RESTRICT cr = dl + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::uint8_t* TM_RESTRICT cp = pass + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int v_lo = w, v_hi = -1;
        if (y > 0 && prev_lo <= prev_hi) {
          const std::int32_t* TM_RESTRICT pr = dl + static_cast<std::size_t>(y - 1) * static_cast<std::size_t>(w);
          const int sx0 = std::max(0, prev_lo - 1);
          const int sx1 = std::min(w - 1, prev_hi + 1);
          if (sx0 == 0 && cp[0]) {
            std::int32_t b = pr[0] + step;
            if (w > 1) b = std::min(b, pr[1] + diag);
            if (b < cr[0]) { cr[0] = b; v_lo = 0; v_hi = 0; }
          }
          const int vx0 = std::max(1, sx0);
          const int vx1 = std::min(w - 2, sx1);
          int bx = vx0;
          alignas(32) std::int32_t vtmp[32];
          for (; bx + 31 <= vx1; bx += 32) {
            if (!any_nonzero32(cp + bx)) continue;
            std::int32_t* TM_RESTRICT crb = cr + bx;
            const std::int32_t* TM_RESTRICT prb = pr + bx;
            const std::uint8_t* TM_RESTRICT cpb = cp + bx;
            int brc = 0;
            for (int k = 0; k < 32; ++k) {
              const std::int32_t cur = crb[k];
              const std::int32_t b = std::min(prb[k] + step, std::min(prb[k - 1], prb[k + 1]) + diag);
              const int better = static_cast<int>(cpb[k] != 0) & static_cast<int>(b < cur);
              vtmp[k] = better ? b : cur;
              brc |= better;
            }
            if (brc) {
              for (int k = 0; k < 32; ++k) crb[k] = vtmp[k];
              if (bx < v_lo) v_lo = bx;
              v_hi = bx + 31;
            }
          }
          if (bx <= vx1) {
            int brc = 0;
            for (int x = bx; x <= vx1; ++x) {
              const std::int32_t b = std::min(pr[x] + step, std::min(pr[x - 1], pr[x + 1]) + diag);
              const int better = static_cast<int>(cp[x] != 0) & static_cast<int>(b < cr[x]);
              cr[x] = better ? b : cr[x];
              brc |= better;
            }
            if (brc) {
              if (bx < v_lo) v_lo = bx;
              v_hi = vx1;
            }
          }
          if (w > 1 && sx1 == w - 1 && cp[w - 1]) {
            const std::int32_t b = std::min(pr[w - 1] + step, pr[w - 2] + diag);
            if (b < cr[w - 1]) { cr[w - 1] = b; if (w - 1 < v_lo) v_lo = w - 1; v_hi = w - 1; }
          }
        }
        int ch_lo = v_lo, ch_hi = v_hi;
        const int h_lo = std::min(cur_lo, v_lo);
        const int h_hi = std::max(cur_hi, v_hi);
        if (h_lo <= h_hi && h_lo + 1 < w) {
          std::int32_t prev = cr[h_lo];
          int h_first = w, h_last = -1;
          const int mid_end = std::min(h_hi, w - 1);
          // Exact AVX2-friendly fixed-32 pre-check: since prev == cr[x-1] entering any block, if no x in
          // [bx..bx+31] satisfies cp[x] && cr[x-1] + step < cr[x], induction guarantees zero pixels change.
          int bx = h_lo + 1;
          for (; bx + 31 <= mid_end; bx += 32) {
            if (!any_nonzero32(cp + bx)) {
              prev = cr[bx + 31];
              continue;
            }
            const std::int32_t* TM_RESTRICT crb = cr + bx;
            const std::uint8_t* TM_RESTRICT cpb = cp + bx;
            int any_imp = 0;
            for (int k = 0; k < 32; ++k)
              any_imp |= static_cast<int>(cpb[k] != 0) & static_cast<int>(crb[k - 1] + step < crb[k]);
            if (!any_imp) {
              prev = cr[bx + 31];
              continue;
            }
#if defined(__AVX2__)
            if (use_avx2_horiz) {
              for (int sub = 0; sub < 32; sub += 8) {
                const int sx = bx + sub;
                std::uint64_t pw;
                std::memcpy(&pw, cp + sx, 8);
                if (pw == 0) {
                  prev = cr[sx + 7];
                } else if (all_nonzero8_word(pw)) {
                  horiz_fwd_avx2_8(cr, sx, step, v_ramp_fwd, v_i32_max, prev, h_first, h_last);
                } else {
                  for (int x = sx; x <= sx + 7; ++x) {
                    const std::int32_t cur = cr[x];
                    const std::int32_t cand = prev + step;
                    if (cp[x] && cand < cur) {
                      cr[x] = cand;
                      prev = cand;
                      if (x < h_first) h_first = x;
                      h_last = x;
                    } else {
                      prev = cur;
                    }
                  }
                }
              }
            } else
#endif
            for (int x = bx; x <= bx + 31; ++x) {
              const std::int32_t cur = cr[x];
              const std::int32_t cand = prev + step;
              if (cp[x] && cand < cur) {
                cr[x] = cand;
                prev = cand;
                if (x < h_first) h_first = x;
                h_last = x;
              } else {
                prev = cur;
              }
            }
          }
          if (bx <= mid_end) {
            for (int x = bx; x <= mid_end; ++x) {
              const std::int32_t cur = cr[x];
              const std::int32_t cand = prev + step;
              if (cp[x] && cand < cur) {
                cr[x] = cand;
                prev = cand;
                if (x < h_first) h_first = x;
                h_last = x;
              } else {
                prev = cur;
              }
            }
          }
          for (int x = mid_end + 1; x < w; ++x) {
            const std::int32_t cand = prev + step;
            if (!cp[x] || cand >= cr[x]) break;
            cr[x] = cand;
            prev = cand;
            if (x < h_first) h_first = x;
            h_last = x;
          }
          if (h_first <= h_last) {
            if (h_first < ch_lo) ch_lo = h_first;
            if (h_last > ch_hi) ch_hi = h_last;
          }
        }
        if (ch_lo <= ch_hi) {
          const int new_lo = std::min(cur_lo, ch_lo);
          const int new_hi = std::max(cur_hi, ch_hi);
          rlo[y] = new_lo;
          rhi[y] = new_hi;
          const auto uy = static_cast<std::size_t>(y);
          if (ch_lo < via_lo[uy]) via_lo[uy] = ch_lo;
          if (ch_hi > via_hi[uy]) via_hi[uy] = ch_hi;
          any_via_dirty = true;
          any_changed = true;
          prev_lo = new_lo;
          prev_hi = new_hi;
        } else {
          prev_lo = cur_lo;
          prev_hi = cur_hi;
        }
      }
      // Pass 2: bottom-to-top, right-to-left (E, SE, S, SW).
      int next_lo = w, next_hi = -1;
      for (int y = h - 1; y >= 0; --y) {
        const int cur_lo = rlo[y], cur_hi = rhi[y];
        rlo[y] = w;
        rhi[y] = -1;  // consumed for this round; set again below if row y changes
        if (cur_lo > cur_hi && next_lo > next_hi) {
          next_lo = w;
          next_hi = -1;
          continue;
        }
        std::int32_t* TM_RESTRICT cr = dl + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        const std::uint8_t* TM_RESTRICT cp = pass + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int v_lo = w, v_hi = -1;
        if (y + 1 < h && next_lo <= next_hi) {
          const std::int32_t* TM_RESTRICT nr = dl + static_cast<std::size_t>(y + 1) * static_cast<std::size_t>(w);
          const int sx0 = std::max(0, next_lo - 1);
          const int sx1 = std::min(w - 1, next_hi + 1);
          if (sx0 == 0 && cp[0]) {
            std::int32_t b = nr[0] + step;
            if (w > 1) b = std::min(b, nr[1] + diag);
            if (b < cr[0]) { cr[0] = b; v_lo = 0; v_hi = 0; }
          }
          const int vx0 = std::max(1, sx0);
          const int vx1 = std::min(w - 2, sx1);
          int bx = vx0;
          alignas(32) std::int32_t vtmp[32];
          for (; bx + 31 <= vx1; bx += 32) {
            if (!any_nonzero32(cp + bx)) continue;
            std::int32_t* TM_RESTRICT crb = cr + bx;
            const std::int32_t* TM_RESTRICT nrb = nr + bx;
            const std::uint8_t* TM_RESTRICT cpb = cp + bx;
            int brc = 0;
            for (int k = 0; k < 32; ++k) {
              const std::int32_t cur = crb[k];
              const std::int32_t b = std::min(nrb[k] + step, std::min(nrb[k - 1], nrb[k + 1]) + diag);
              const int better = static_cast<int>(cpb[k] != 0) & static_cast<int>(b < cur);
              vtmp[k] = better ? b : cur;
              brc |= better;
            }
            if (brc) {
              for (int k = 0; k < 32; ++k) crb[k] = vtmp[k];
              if (bx < v_lo) v_lo = bx;
              v_hi = bx + 31;
            }
          }
          if (bx <= vx1) {
            int brc = 0;
            for (int x = bx; x <= vx1; ++x) {
              const std::int32_t b = std::min(nr[x] + step, std::min(nr[x - 1], nr[x + 1]) + diag);
              const int better = static_cast<int>(cp[x] != 0) & static_cast<int>(b < cr[x]);
              cr[x] = better ? b : cr[x];
              brc |= better;
            }
            if (brc) {
              if (bx < v_lo) v_lo = bx;
              v_hi = vx1;
            }
          }
          if (w > 1 && sx1 == w - 1 && cp[w - 1]) {
            const std::int32_t b = std::min(nr[w - 1] + step, nr[w - 2] + diag);
            if (b < cr[w - 1]) { cr[w - 1] = b; if (w - 1 < v_lo) v_lo = w - 1; v_hi = w - 1; }
          }
        }
        int ch_lo = v_lo, ch_hi = v_hi;
        const int h_lo = std::min(cur_lo, v_lo);
        const int h_hi = std::max(cur_hi, v_hi);
        if (h_lo <= h_hi && h_hi > 0) {
          std::int32_t prev = cr[h_hi];
          int h_first = w, h_last = -1;
          const int mid_start = std::max(h_lo, 0);
          // Exact AVX2-friendly fixed-32 pre-check for reverse sweep (prev == cr[x+1] entering any block).
          int bx = h_hi - 1;
          for (; bx - 31 >= mid_start; bx -= 32) {
            const int bs = bx - 31;
            if (!any_nonzero32(cp + bs)) {
              prev = cr[bs];
              continue;
            }
            const std::int32_t* TM_RESTRICT crb = cr + bs;
            const std::uint8_t* TM_RESTRICT cpb = cp + bs;
            int any_imp = 0;
            for (int k = 0; k < 32; ++k)
              any_imp |= static_cast<int>(cpb[k] != 0) & static_cast<int>(crb[k + 1] + step < crb[k]);
            if (!any_imp) {
              prev = cr[bs];
              continue;
            }
#if defined(__AVX2__)
            if (use_avx2_horiz) {
              for (int sub = 24; sub >= 0; sub -= 8) {
                const int sbs = bs + sub;
                std::uint64_t pw;
                std::memcpy(&pw, cp + sbs, 8);
                if (pw == 0) {
                  prev = cr[sbs];
                } else if (all_nonzero8_word(pw)) {
                  horiz_rev_avx2_8(cr, sbs, step, v_ramp_rev, v_i32_max, prev, h_first, h_last);
                } else {
                  for (int x = sbs + 7; x >= sbs; --x) {
                    const std::int32_t cur = cr[x];
                    const std::int32_t cand = prev + step;
                    if (cp[x] && cand < cur) {
                      cr[x] = cand;
                      prev = cand;
                      h_first = x;
                      if (x > h_last) h_last = x;
                    } else {
                      prev = cur;
                    }
                  }
                }
              }
            } else
#endif
            for (int x = bx; x >= bs; --x) {
              const std::int32_t cur = cr[x];
              const std::int32_t cand = prev + step;
              if (cp[x] && cand < cur) {
                cr[x] = cand;
                prev = cand;
                h_first = x;
                if (x > h_last) h_last = x;
              } else {
                prev = cur;
              }
            }
          }
          if (bx >= mid_start) {
            for (int x = bx; x >= mid_start; --x) {
              const std::int32_t cur = cr[x];
              const std::int32_t cand = prev + step;
              if (cp[x] && cand < cur) {
                cr[x] = cand;
                prev = cand;
                h_first = x;
                if (x > h_last) h_last = x;
              } else {
                prev = cur;
              }
            }
          }
          for (int x = mid_start - 1; x >= 0; --x) {
            const std::int32_t cand = prev + step;
            if (!cp[x] || cand >= cr[x]) break;
            cr[x] = cand;
            prev = cand;
            h_first = x;
            if (x > h_last) h_last = x;
          }
          if (h_first <= h_last) {
            if (h_first < ch_lo) ch_lo = h_first;
            if (h_last > ch_hi) ch_hi = h_last;
          }
        }
        if (ch_lo <= ch_hi) {
          rlo[y] = ch_lo;
          rhi[y] = ch_hi;
          const auto uy = static_cast<std::size_t>(y);
          if (ch_lo < via_lo[uy]) via_lo[uy] = ch_lo;
          if (ch_hi > via_hi[uy]) via_hi[uy] = ch_hi;
          any_via_dirty = true;
          any_changed = true;
          next_lo = std::min(cur_lo, ch_lo);
          next_hi = std::max(cur_hi, ch_hi);
        } else {
          next_lo = cur_lo;
          next_hi = cur_hi;
        }
      }
    }
    if (L > 1 && any_via_dirty) {
      any_via_dirty = false;
      for (const std::size_t idx : blocked_targets) out[idx] = 0;
      for (int y = 0; y < h; ++y) {
        const auto uy = static_cast<std::size_t>(y);
        const int vlo = via_lo[uy], vhi = via_hi[uy];
        if (vlo > vhi) continue;
        via_lo[uy] = w;
        via_hi[uy] = -1;
        const std::size_t r0 = uy * static_cast<std::size_t>(w);
        const std::uint8_t* TM_RESTRICT vp = p.via_pass + r0;
        if (L == 2) {
          std::int32_t* TM_RESTRICT d0 = out.data() + r0;
          std::int32_t* TM_RESTRICT d1 = out.data() + n + r0;
          const std::uint8_t* TM_RESTRICT p0 = p.pass + r0;
          const std::uint8_t* TM_RESTRICT p1 = p.pass + n + r0;
          int l0_lo = w, l0_hi = -1, l1_lo = w, l1_hi = -1;
          int bx = vlo;
          for (; bx + 31 <= vhi; bx += 32) {
            if (!any_nonzero32(vp + bx)) continue;
            std::int32_t* TM_RESTRICT b_d0 = d0 + bx;
            std::int32_t* TM_RESTRICT b_d1 = d1 + bx;
            const std::uint8_t* TM_RESTRICT b_p0 = p0 + bx;
            const std::uint8_t* TM_RESTRICT b_p1 = p1 + bx;
            const std::uint8_t* TM_RESTRICT b_vp = vp + bx;
            int rc0 = 0, rc1 = 0;
            for (int k = 0; k < 32; ++k) {
              const std::int32_t v0 = b_d0[k], v1 = b_d1[k];
              const std::int32_t c0 = v1 + via, c1 = v0 + via;
              const std::uint8_t vx = b_vp[k];
              const int b0 = static_cast<int>((vx & b_p0[k]) != 0) & static_cast<int>(c0 < v0);
              const int b1 = static_cast<int>((vx & b_p1[k]) != 0) & static_cast<int>(c1 < v1);
              b_d0[k] = b0 ? c0 : v0;
              b_d1[k] = b1 ? c1 : v1;
              rc0 |= b0;
              rc1 |= b1;
            }
            if (rc0) { if (bx < l0_lo) l0_lo = bx; l0_hi = bx + 31; }
            if (rc1) { if (bx < l1_lo) l1_lo = bx; l1_hi = bx + 31; }
          }
          if (bx <= vhi) {
            int rc0 = 0, rc1 = 0;
            for (int x = bx; x <= vhi; ++x) {
              const std::int32_t v0 = d0[x], v1 = d1[x];
              const std::int32_t c0 = v1 + via, c1 = v0 + via;
              const int b0 = static_cast<int>((vp[x] & p0[x]) != 0) & static_cast<int>(c0 < v0);
              const int b1 = static_cast<int>((vp[x] & p1[x]) != 0) & static_cast<int>(c1 < v1);
              d0[x] = b0 ? c0 : v0;
              d1[x] = b1 ? c1 : v1;
              rc0 |= b0;
              rc1 |= b1;
            }
            if (rc0) { if (bx < l0_lo) l0_lo = bx; l0_hi = vhi; }
            if (rc1) { if (bx < l1_lo) l1_lo = bx; l1_hi = vhi; }
          }
          if (l0_lo <= l0_hi) {
            if (l0_lo < row_lo[uy]) row_lo[uy] = l0_lo;
            if (l0_hi > row_hi[uy]) row_hi[uy] = l0_hi;
            any_changed = true;
          }
          if (l1_lo <= l1_hi) {
            const std::size_t ry = H + uy;
            if (l1_lo < row_lo[ry]) row_lo[ry] = l1_lo;
            if (l1_hi > row_hi[ry]) row_hi[ry] = l1_hi;
            any_changed = true;
          }
        } else if (L == 4) {
          std::int32_t* TM_RESTRICT d0 = out.data() + r0;
          std::int32_t* TM_RESTRICT d1 = out.data() + n + r0;
          std::int32_t* TM_RESTRICT d2 = out.data() + 2 * n + r0;
          std::int32_t* TM_RESTRICT d3 = out.data() + 3 * n + r0;
          const std::uint8_t* TM_RESTRICT p0 = p.pass + r0;
          const std::uint8_t* TM_RESTRICT p1 = p.pass + n + r0;
          const std::uint8_t* TM_RESTRICT p2 = p.pass + 2 * n + r0;
          const std::uint8_t* TM_RESTRICT p3 = p.pass + 3 * n + r0;
          int llo[4] = {w, w, w, w}, lhi[4] = {-1, -1, -1, -1};
          int bx = vlo;
          for (; bx + 31 <= vhi; bx += 32) {
            if (!any_nonzero32(vp + bx)) continue;
            std::int32_t* TM_RESTRICT b_d0 = d0 + bx;
            std::int32_t* TM_RESTRICT b_d1 = d1 + bx;
            std::int32_t* TM_RESTRICT b_d2 = d2 + bx;
            std::int32_t* TM_RESTRICT b_d3 = d3 + bx;
            const std::uint8_t* TM_RESTRICT b_p0 = p0 + bx;
            const std::uint8_t* TM_RESTRICT b_p1 = p1 + bx;
            const std::uint8_t* TM_RESTRICT b_p2 = p2 + bx;
            const std::uint8_t* TM_RESTRICT b_p3 = p3 + bx;
            const std::uint8_t* TM_RESTRICT b_vp = vp + bx;
            int rc0 = 0, rc1 = 0, rc2 = 0, rc3 = 0;
            for (int k = 0; k < 32; ++k) {
              const std::int32_t v0 = b_d0[k], v1 = b_d1[k], v2 = b_d2[k], v3 = b_d3[k];
              const std::int32_t c = std::min(std::min(v0, v1), std::min(v2, v3)) + via;
              const std::uint8_t vx = b_vp[k];
              const int b0 = static_cast<int>((vx & b_p0[k]) != 0) & static_cast<int>(c < v0);
              const int b1 = static_cast<int>((vx & b_p1[k]) != 0) & static_cast<int>(c < v1);
              const int b2 = static_cast<int>((vx & b_p2[k]) != 0) & static_cast<int>(c < v2);
              const int b3 = static_cast<int>((vx & b_p3[k]) != 0) & static_cast<int>(c < v3);
              b_d0[k] = b0 ? c : v0;
              b_d1[k] = b1 ? c : v1;
              b_d2[k] = b2 ? c : v2;
              b_d3[k] = b3 ? c : v3;
              rc0 |= b0; rc1 |= b1; rc2 |= b2; rc3 |= b3;
            }
            if (rc0) { if (bx < llo[0]) llo[0] = bx; lhi[0] = bx + 31; }
            if (rc1) { if (bx < llo[1]) llo[1] = bx; lhi[1] = bx + 31; }
            if (rc2) { if (bx < llo[2]) llo[2] = bx; lhi[2] = bx + 31; }
            if (rc3) { if (bx < llo[3]) llo[3] = bx; lhi[3] = bx + 31; }
          }
          if (bx <= vhi) {
            int rc0 = 0, rc1 = 0, rc2 = 0, rc3 = 0;
            for (int x = bx; x <= vhi; ++x) {
              const std::int32_t v0 = d0[x], v1 = d1[x], v2 = d2[x], v3 = d3[x];
              const std::int32_t c = std::min(std::min(v0, v1), std::min(v2, v3)) + via;
              const std::uint8_t vx = vp[x];
              const int b0 = static_cast<int>((vx & p0[x]) != 0) & static_cast<int>(c < v0);
              const int b1 = static_cast<int>((vx & p1[x]) != 0) & static_cast<int>(c < v1);
              const int b2 = static_cast<int>((vx & p2[x]) != 0) & static_cast<int>(c < v2);
              const int b3 = static_cast<int>((vx & p3[x]) != 0) & static_cast<int>(c < v3);
              d0[x] = b0 ? c : v0;
              d1[x] = b1 ? c : v1;
              d2[x] = b2 ? c : v2;
              d3[x] = b3 ? c : v3;
              rc0 |= b0; rc1 |= b1; rc2 |= b2; rc3 |= b3;
            }
            if (rc0) { if (bx < llo[0]) llo[0] = bx; lhi[0] = vhi; }
            if (rc1) { if (bx < llo[1]) llo[1] = bx; lhi[1] = vhi; }
            if (rc2) { if (bx < llo[2]) llo[2] = bx; lhi[2] = vhi; }
            if (rc3) { if (bx < llo[3]) llo[3] = bx; lhi[3] = vhi; }
          }
          for (int l = 0; l < 4; ++l) {
            if (llo[l] <= lhi[l]) {
              const std::size_t ry = static_cast<std::size_t>(l) * H + uy;
              if (llo[l] < row_lo[ry]) row_lo[ry] = llo[l];
              if (lhi[l] > row_hi[ry]) row_hi[ry] = lhi[l];
              any_changed = true;
            }
          }
        } else {
          // 32-column L1-tiled AVX2 via relaxation for L != 2, 4 (avoids register spilling on L >= 6).
          alignas(32) std::int32_t best_blk[32];
          alignas(32) std::int32_t dtmp[32];
          int bx = vlo;
          for (; bx + 31 <= vhi; bx += 32) {
            if (!any_nonzero32(vp + bx)) continue;
            const std::int32_t* TM_RESTRICT d0 = out.data() + r0 + bx;
            for (int k = 0; k < 32; ++k) best_blk[k] = d0[k];
            for (int l = 1; l < L; ++l) {
              const std::int32_t* TM_RESTRICT dl = out.data() + static_cast<std::size_t>(l) * n + r0 + bx;
              for (int k = 0; k < 32; ++k) best_blk[k] = std::min(best_blk[k], dl[k]);
            }
            for (int k = 0; k < 32; ++k) best_blk[k] += via;
            const std::uint8_t* TM_RESTRICT vpb = vp + bx;
            for (int l = 0; l < L; ++l) {
              std::int32_t* TM_RESTRICT dl = out.data() + static_cast<std::size_t>(l) * n + r0 + bx;
              const std::uint8_t* TM_RESTRICT pl = p.pass + static_cast<std::size_t>(l) * n + r0 + bx;
              int brc = 0;
              for (int k = 0; k < 32; ++k) {
                const std::int32_t cur = dl[k];
                const std::int32_t c = best_blk[k];
                const int better = static_cast<int>((vpb[k] & pl[k]) != 0) & static_cast<int>(c < cur);
                dtmp[k] = better ? c : cur;
                brc |= better;
              }
              if (brc) {
                for (int k = 0; k < 32; ++k) dl[k] = dtmp[k];
                const std::size_t ry = static_cast<std::size_t>(l) * H + uy;
                if (bx < row_lo[ry]) row_lo[ry] = bx;
                if (bx + 31 > row_hi[ry]) row_hi[ry] = bx + 31;
                any_changed = true;
              }
            }
          }
          if (bx <= vhi) {
            const int cnt = vhi - bx + 1;
            const std::int32_t* TM_RESTRICT d0 = out.data() + r0 + bx;
            for (int k = 0; k < cnt; ++k) best_blk[k] = d0[k];
            for (int l = 1; l < L; ++l) {
              const std::int32_t* TM_RESTRICT dl = out.data() + static_cast<std::size_t>(l) * n + r0 + bx;
              for (int k = 0; k < cnt; ++k) best_blk[k] = std::min(best_blk[k], dl[k]);
            }
            for (int k = 0; k < cnt; ++k) best_blk[k] += via;
            const std::uint8_t* TM_RESTRICT vpb = vp + bx;
            for (int l = 0; l < L; ++l) {
              std::int32_t* TM_RESTRICT dl = out.data() + static_cast<std::size_t>(l) * n + r0 + bx;
              const std::uint8_t* TM_RESTRICT pl = p.pass + static_cast<std::size_t>(l) * n + r0 + bx;
              int brc = 0;
              for (int k = 0; k < cnt; ++k) {
                const std::int32_t c = best_blk[k];
                const int better = static_cast<int>((vpb[k] & pl[k]) != 0) & static_cast<int>(c < dl[k]);
                dl[k] = better ? c : dl[k];
                brc |= better;
              }
              if (brc) {
                const std::size_t ry = static_cast<std::size_t>(l) * H + uy;
                if (bx < row_lo[ry]) row_lo[ry] = bx;
                if (vhi > row_hi[ry]) row_hi[ry] = vhi;
                any_changed = true;
              }
            }
          }
        }
      }
      for (const std::size_t idx : blocked_targets) out[idx] = kFieldInf;
    }
  }
  for (const std::size_t idx : blocked_targets) out[idx] = 0;
  return rounds;
}
#undef TM_RESTRICT

#if !TM_HAVE_CUDA && !TM_HAVE_METAL
GpuStatus field_gpu(int, const FieldProblem&, std::vector<std::int32_t>& out) {
  out.clear();
  return {false, "built without GPU support"};
}
#endif

}  // namespace tmk::gpu
