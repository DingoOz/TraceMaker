// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Uniform spatial hash grid over a bounding box (design doc 03 §2): O(1) insert, box queries return each
// id at most once per query via a generation stamp.
#include <algorithm>
#include <bit>
#include <cstdint>
#include <vector>

#include "geom/point.hpp"

namespace tmk::index {

// Exact unsigned integer division by a runtime-constant divisor d >= 1 for dividends x < 2^63
// (Granlund-Montgomery multiply-shift: 2 cycles instead of 40-90 cycles for 64-bit idiv).
struct FastDivU64 {
  std::uint64_t mul = 1;
  int shift = 0;
  bool pow2 = true;

  FastDivU64() = default;
  explicit FastDivU64(std::uint64_t d) {
    if (d <= 1) {
      mul = 1;
      shift = 0;
      pow2 = true;
      return;
    }
    if ((d & (d - 1)) == 0) {
      mul = 1;
      shift = std::countr_zero(d);
      pow2 = true;
      return;
    }
    pow2 = false;
    const int s = std::bit_width(d) - 1;
    __extension__ using u128 = unsigned __int128;
    mul = static_cast<std::uint64_t>(((u128{1} << (64 + s)) + d - 1) / d);
    shift = s;
  }

  std::uint64_t operator()(std::uint64_t x) const {
    if (pow2) return x >> shift;
    __extension__ using u128 = unsigned __int128;
    return static_cast<std::uint64_t>((static_cast<u128>(x) * mul) >> (64 + shift));
  }
};

class UniformGrid {
 public:
  // When `allow_big` is true (order-independent fixed grids), items spanning > 64 cells (e.g. board-spanning
  // zone fills) are stored once in `big_items_` instead of duplicating into every grid cell.
  UniformGrid(geom::Box bounds, Coord cell, std::size_t max_ids, bool allow_big = false)
      : b_(bounds),
        cell_(static_cast<Coord>(std::bit_ceil(static_cast<std::uint64_t>(std::max<Coord>(cell, 1))))),
        shift_(std::countr_zero(static_cast<std::uint64_t>(cell_))),
        allow_big_(allow_big),
        stamp_(max_ids, 0) {
    nx_ = static_cast<int>(static_cast<std::uint64_t>(b_.x1 - b_.x0) >> shift_) + 1;
    ny_ = static_cast<int>(static_cast<std::uint64_t>(b_.y1 - b_.y0) >> shift_) + 1;
    cells_.resize(static_cast<std::size_t>(nx_) * static_cast<std::size_t>(ny_));
  }

  void insert(int id, const geom::Box& box) {
    if (frozen_) unfreeze();
    if (static_cast<std::size_t>(id) >= stamp_.size()) stamp_.resize(static_cast<std::size_t>(id) * 2 + 16, 0);
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    if (allow_big_ && static_cast<std::int64_t>(x1 - x0 + 1) * static_cast<std::int64_t>(y1 - y0 + 1) > 64) {
      big_items_.push_back(id);
      return;
    }
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) cells_[idx(x, y)].push_back(id);
  }

  // Removes `id` from the cells of `box` (the box it was inserted with).
  void erase(int id, const geom::Box& box) {
    if (frozen_) unfreeze();
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    if (allow_big_ && static_cast<std::int64_t>(x1 - x0 + 1) * static_cast<std::int64_t>(y1 - y0 + 1) > 64) {
      std::erase(big_items_, id);
      return;
    }
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x) std::erase(cells_[idx(x, y)], id);
  }

  // Packs per-cell vectors into a single contiguous CSR buffer for cache-friendly read-only queries.
  void freeze() {
    if (frozen_) return;
    flat_off_.resize(cells_.size() + 1);
    std::size_t total = 0;
    for (std::size_t i = 0; i < cells_.size(); ++i) {
      flat_off_[i] = static_cast<std::uint32_t>(total);
      total += cells_[i].size();
    }
    flat_off_[cells_.size()] = static_cast<std::uint32_t>(total);
    flat_items_.resize(total);
    std::size_t pos = 0;
    for (const auto& c : cells_) {
      for (int id : c) flat_items_[pos++] = id;
    }
    max_id_ = stamp_.size();
    std::vector<std::vector<int>>().swap(cells_);
    frozen_ = true;
  }

  bool is_frozen() const { return frozen_; }

  // Thread-safe const query on a frozen UniformGrid using a flat per-thread stamp buffer.
  template <class F>
  void query_frozen(const geom::Box& box, F&& f) const {
    for (const int id : big_items_) f(id);
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    const std::uint32_t* const off = flat_off_.data();
    const int* const items = flat_items_.data();
    if (x0 == x1 && y0 == y1) {
      const std::size_t c = idx(x0, y0);
      const std::uint32_t a = off[c], b = off[c + 1];
      for (std::uint32_t k = a; k < b; ++k) f(items[k]);
      return;
    }
    auto& ts = tls_frozen_stamp();
    if (ts.stamp.size() < max_id_) ts.stamp.resize(max_id_, 0);
    if (++ts.gen == 0) {
      std::fill(ts.stamp.begin(), ts.stamp.end(), std::uint16_t{0});
      ts.gen = 1;
    }
    std::uint16_t* const st = ts.stamp.data();
    const std::uint16_t g = ts.gen;
    for (int y = y0; y <= y1; ++y) {
      const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
      for (int x = x0; x <= x1; ++x) {
        const std::size_t c = row + static_cast<std::size_t>(x);
        const std::uint32_t a = off[c], b = off[c + 1];
        for (std::uint32_t k = a; k < b; ++k) {
          const int id = items[k];
          if (st[static_cast<std::size_t>(id)] == g) continue;
          st[static_cast<std::size_t>(id)] = g;
          f(id);
        }
      }
    }
  }

  // Thread-safe const query_until on a frozen UniformGrid using a flat per-thread stamp buffer.
  template <class F>
  void query_until_frozen(const geom::Box& box, F&& f) const {
    for (const int id : big_items_)
      if (f(id)) return;
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    const std::uint32_t* const off = flat_off_.data();
    const int* const items = flat_items_.data();
    if (x0 == x1 && y0 == y1) {
      const std::size_t c = idx(x0, y0);
      const std::uint32_t a = off[c], b = off[c + 1];
      for (std::uint32_t k = a; k < b; ++k)
        if (f(items[k])) return;
      return;
    }
    const int nspan = (x1 - x0 + 1) * (y1 - y0 + 1);
    if (nspan <= 9) {
      int occ = 0;
      std::size_t only_c = 0;
      for (int y = y0; y <= y1; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
        for (int x = x0; x <= x1; ++x) {
          const std::size_t c = row + static_cast<std::size_t>(x);
          if (off[c] != off[c + 1]) {
            only_c = c;
            ++occ;
          }
        }
      }
      if (occ == 0) return;
      if (occ == 1) {
        const std::uint32_t a = off[only_c], b = off[only_c + 1];
        for (std::uint32_t k = a; k < b; ++k)
          if (f(items[k])) return;
        return;
      }
    }
    auto& ts = tls_frozen_stamp();
    if (ts.stamp.size() < max_id_) ts.stamp.resize(max_id_, 0);
    if (++ts.gen == 0) {
      std::fill(ts.stamp.begin(), ts.stamp.end(), std::uint16_t{0});
      ts.gen = 1;
    }
    std::uint16_t* const st = ts.stamp.data();
    const std::uint16_t g = ts.gen;
    for (int y = y0; y <= y1; ++y) {
      const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
      for (int x = x0; x <= x1; ++x) {
        const std::size_t c = row + static_cast<std::size_t>(x);
        const std::uint32_t a = off[c], b = off[c + 1];
        for (std::uint32_t k = a; k < b; ++k) {
          const int id = items[k];
          if (st[static_cast<std::size_t>(id)] == g) continue;
          st[static_cast<std::size_t>(id)] = g;
          if (f(id)) return;
        }
      }
    }
  }

  // Calls f(id) once for every id whose inserted box shares a cell with `box`.
  template <class F>
  void query(const geom::Box& box, F&& f) {
    for (const int id : big_items_) f(id);
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    if (x0 == x1 && y0 == y1) {
      const std::size_t c = idx(x0, y0);
      if (frozen_) {
        const std::uint32_t a = flat_off_[c], b = flat_off_[c + 1];
        for (std::uint32_t k = a; k < b; ++k) f(flat_items_[k]);
      } else {
        for (int id : cells_[c]) f(id);
      }
      return;
    }
    if (++gen_ == 0) {
      std::fill(stamp_.begin(), stamp_.end(), std::uint16_t{0});
      gen_ = 1;
    }
    if (frozen_) {
      const std::uint32_t* const off = flat_off_.data();
      const int* const items = flat_items_.data();
      std::uint16_t* const st = stamp_.data();
      const std::uint16_t g = gen_;
      for (int y = y0; y <= y1; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
        for (int x = x0; x <= x1; ++x) {
          const std::size_t c = row + static_cast<std::size_t>(x);
          const std::uint32_t a = off[c], b = off[c + 1];
          for (std::uint32_t k = a; k < b; ++k) {
            const int id = items[k];
            if (st[static_cast<std::size_t>(id)] == g) continue;
            st[static_cast<std::size_t>(id)] = g;
            f(id);
          }
        }
      }
    } else {
      std::uint16_t* const st = stamp_.data();
      const std::uint16_t g = gen_;
      for (int y = y0; y <= y1; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
        for (int x = x0; x <= x1; ++x)
          for (int id : cells_[row + static_cast<std::size_t>(x)]) {
            if (st[static_cast<std::size_t>(id)] == g) continue;
            st[static_cast<std::size_t>(id)] = g;
            f(id);
          }
      }
    }
  }

  // Like query(), but stops scanning immediately when f(id) returns true.
  template <class F>
  void query_until(const geom::Box& box, F&& f) {
    for (const int id : big_items_)
      if (f(id)) return;
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    if (x0 == x1 && y0 == y1) {
      const std::size_t c = idx(x0, y0);
      if (frozen_) {
        const std::uint32_t a = flat_off_[c], b = flat_off_[c + 1];
        for (std::uint32_t k = a; k < b; ++k)
          if (f(flat_items_[k])) return;
      } else {
        for (int id : cells_[c])
          if (f(id)) return;
      }
      return;
    }
    const int nspan = (x1 - x0 + 1) * (y1 - y0 + 1);
    if (frozen_) {
      const std::uint32_t* const off = flat_off_.data();
      const int* const items = flat_items_.data();
      if (nspan <= 9) {
        int occ = 0;
        std::size_t only_c = 0;
        for (int y = y0; y <= y1; ++y) {
          const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
          for (int x = x0; x <= x1; ++x) {
            const std::size_t c = row + static_cast<std::size_t>(x);
            if (off[c] != off[c + 1]) {
              only_c = c;
              ++occ;
            }
          }
        }
        if (occ == 0) return;
        if (occ == 1) {
          const std::uint32_t a = off[only_c], b = off[only_c + 1];
          for (std::uint32_t k = a; k < b; ++k)
            if (f(items[k])) return;
          return;
        }
      }
      if (++gen_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), std::uint16_t{0});
        gen_ = 1;
      }
      std::uint16_t* const st = stamp_.data();
      const std::uint16_t g = gen_;
      for (int y = y0; y <= y1; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
        for (int x = x0; x <= x1; ++x) {
          const std::size_t c = row + static_cast<std::size_t>(x);
          const std::uint32_t a = off[c], b = off[c + 1];
          for (std::uint32_t k = a; k < b; ++k) {
            const int id = items[k];
            if (st[static_cast<std::size_t>(id)] == g) continue;
            st[static_cast<std::size_t>(id)] = g;
            if (f(id)) return;
          }
        }
      }
    } else {
      if (nspan <= 9) {
        int occ = 0;
        std::size_t only_c = 0;
        for (int y = y0; y <= y1; ++y) {
          const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
          for (int x = x0; x <= x1; ++x) {
            const std::size_t c = row + static_cast<std::size_t>(x);
            if (!cells_[c].empty()) {
              only_c = c;
              ++occ;
            }
          }
        }
        if (occ == 0) return;
        if (occ == 1) {
          for (int id : cells_[only_c])
            if (f(id)) return;
          return;
        }
      }
      if (++gen_ == 0) {
        std::fill(stamp_.begin(), stamp_.end(), std::uint16_t{0});
        gen_ = 1;
      }
      std::uint16_t* const st = stamp_.data();
      const std::uint16_t g = gen_;
      for (int y = y0; y <= y1; ++y) {
        const std::size_t row = static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_);
        for (int x = x0; x <= x1; ++x)
          for (int id : cells_[row + static_cast<std::size_t>(x)]) {
            if (st[static_cast<std::size_t>(id)] == g) continue;
            st[static_cast<std::size_t>(id)] = g;
            if (f(id)) return;
          }
      }
    }
  }

  // Thread-safe const box query: appends every id whose inserted box shares a cell with `box`, sorted and deduplicated.
  void query_sorted(const geom::Box& box, std::vector<int>& out) const {
    out.clear();
    out.insert(out.end(), big_items_.begin(), big_items_.end());
    int x0, y0, x1, y1;
    range(box, x0, y0, x1, y1);
    if (frozen_) {
      for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
          const std::size_t c = idx(x, y);
          const std::uint32_t a = flat_off_[c], b = flat_off_[c + 1];
          out.insert(out.end(), flat_items_.begin() + static_cast<std::ptrdiff_t>(a),
                     flat_items_.begin() + static_cast<std::ptrdiff_t>(b));
        }
    } else {
      for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
          const auto& cell = cells_[idx(x, y)];
          out.insert(out.end(), cell.begin(), cell.end());
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }

 private:
  struct TlsFrozenStamp {
    std::vector<std::uint16_t> stamp;
    std::uint16_t gen = 0;
  };
  static TlsFrozenStamp& tls_frozen_stamp() {
    static thread_local TlsFrozenStamp ts;
    return ts;
  }
  void unfreeze() {
    cells_.assign(static_cast<std::size_t>(nx_) * static_cast<std::size_t>(ny_), {});
    for (std::size_t i = 0; i < cells_.size(); ++i) {
      cells_[i].assign(flat_items_.begin() + static_cast<std::ptrdiff_t>(flat_off_[i]),
                       flat_items_.begin() + static_cast<std::ptrdiff_t>(flat_off_[i + 1]));
    }
    flat_off_.clear();
    flat_items_.clear();
    frozen_ = false;
  }
  std::size_t idx(int x, int y) const { return static_cast<std::size_t>(y) * static_cast<std::size_t>(nx_) + static_cast<std::size_t>(x); }
  int cell_x(Coord v) const {
    if (v <= b_.x0) return 0;
    const std::uint64_t q = static_cast<std::uint64_t>(v - b_.x0) >> shift_;
    return q >= static_cast<std::uint64_t>(nx_ - 1) ? nx_ - 1 : static_cast<int>(q);
  }
  int cell_y(Coord v) const {
    if (v <= b_.y0) return 0;
    const std::uint64_t q = static_cast<std::uint64_t>(v - b_.y0) >> shift_;
    return q >= static_cast<std::uint64_t>(ny_ - 1) ? ny_ - 1 : static_cast<int>(q);
  }
  void range(const geom::Box& box, int& x0, int& y0, int& x1, int& y1) const {
    x0 = cell_x(box.x0); x1 = cell_x(box.x1); y0 = cell_y(box.y0); y1 = cell_y(box.y1);
  }

  geom::Box b_;
  Coord cell_;
  int shift_ = 0;
  int nx_ = 1, ny_ = 1;
  bool allow_big_ = false;
  std::vector<std::vector<int>> cells_;
  std::vector<int> big_items_;
  std::vector<std::uint32_t> flat_off_;
  std::vector<int> flat_items_;
  std::size_t max_id_ = 0;
  bool frozen_ = false;
  std::vector<std::uint16_t> stamp_;
  std::uint16_t gen_ = 0;
};

}  // namespace tmk::index
