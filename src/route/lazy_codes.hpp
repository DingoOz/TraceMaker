// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Lattice-indexed obstacle codes that start "not computed" (INT32_MIN) and are allocated in chunks on first write.
// The router's per-class caches cover the whole board lattice on every layer, but a run touches only the cells its
// windows reach: a full array per class was 1.6 GB per router on KiCad-Library_Teensy_test_layout, and filling it
// with INT32_MIN 3-5 % of the run. Reading an unallocated chunk gives INT32_MIN, as the full array did.
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace tmk::route {

// Allocates an uninitialised array of trivial elements (no redundant zero-fill before overwriting or stamped writes).
template <class T>
std::unique_ptr<T[]> alloc_uninit(std::size_t n) {
#if defined(__cpp_lib_smart_ptr_for_overwrite) && __cpp_lib_smart_ptr_for_overwrite >= 202002L
  return std::make_unique_for_overwrite<T[]>(n);
#else
  return std::unique_ptr<T[]>(new T[n]);
#endif
}

class LazyCodes {
 public:
  static constexpr std::int32_t kUnknown = INT32_MIN;
  static constexpr std::size_t kShift = 9;  // 512 entries (2 KB): matches narrow search windows without over-allocating wide rows
  static constexpr std::size_t kChunk = std::size_t{1} << kShift;

  // n entries, all unknown; drops any earlier contents. `counter`, if given, is kept equal to the bytes held, summed
  // with any other LazyCodes sharing it (the router bounds its caches' total, issue #54).
  void init(std::size_t n, std::size_t* counter = nullptr) {
    release();
    n_ = n;
    counter_ = counter;
    chunks_.clear();
    chunks_.resize((n + kChunk - 1) / kChunk);
  }
  // Every entry back to unknown, freeing the chunks.
  void release() {
    for (auto& c : chunks_)
      if (c) {
        c.reset();
        if (counter_) *counter_ -= kChunk * sizeof(std::int32_t);
      }
  }
  bool empty() const { return n_ == 0; }
  std::size_t size() const { return n_; }

  // The entry, allocating its chunk (all unknown) if needed.
  std::int32_t& operator[](std::size_t i) {
    auto& c = chunks_[i >> kShift];
    if (!c) {
      c = alloc_uninit<std::int32_t>(kChunk);
      std::fill_n(c.get(), kChunk, kUnknown);
      if (counter_) *counter_ += kChunk * sizeof(std::int32_t);
    }
    return c[i & (kChunk - 1)];
  }
  // The entry without allocating: unknown where nothing was written.
  std::int32_t get(std::size_t i) const {
    const auto& c = chunks_[i >> kShift];
    return c ? c[i & (kChunk - 1)] : kUnknown;
  }
  // Calls f(offset, val) for every computed (non-unknown) entry in [base, base + len), skipping unallocated chunks.
  template <class F>
  void for_each_known(std::size_t base, std::size_t len, F&& f) const {
    std::size_t pos = 0;
    while (pos < len) {
      const std::size_t idx = base + pos;
      const std::size_t off = idx & (kChunk - 1);
      const std::size_t take = std::min(len - pos, kChunk - off);
      if (const std::int32_t* p = chunks_[idx >> kShift].get()) {
        for (std::size_t k = 0; k < take; ++k) {
          const std::int32_t v = p[off + k];
          if (v != kUnknown) f(pos + k, v);
        }
      }
      pos += take;
    }
  }
  // Marks row[offset] = 0 for every computed entry in [base, base + len) that is neither free_code nor net.
  // Branchless inner loop auto-vectorizes with AVX2 while skipping unallocated chunks.
  void mask_blocked_row(std::size_t base, std::size_t len, std::int32_t free_code, std::int32_t net, std::uint8_t* row) const {
    std::size_t pos = 0;
    while (pos < len) {
      const std::size_t idx = base + pos;
      const std::size_t off = idx & (kChunk - 1);
      const std::size_t take = std::min(len - pos, kChunk - off);
      if (const std::int32_t* p = chunks_[idx >> kShift].get()) {
        const std::int32_t* src = p + off;
        std::uint8_t* dst = row + pos;
        for (std::size_t k = 0; k < take; ++k) {
          const std::int32_t v = src[k];
          const int blk = static_cast<int>(v != kUnknown) & static_cast<int>(v != free_code) & static_cast<int>(v != net);
          if (blk) dst[k] = 0;
        }
      }
      pos += take;
    }
  }
  // Bytes held by allocated chunks (diagnostics, test).
  std::size_t bytes() const {
    std::size_t b = 0;
    for (const auto& c : chunks_) b += c ? kChunk * sizeof(std::int32_t) : 0;
    return b;
  }

 private:
  std::size_t n_ = 0;
  std::size_t* counter_ = nullptr;
  std::vector<std::unique_ptr<std::int32_t[]>> chunks_;
};

// Sparse zero-initialised uint16_t counters allocated in 8 KB chunks on first non-zero write.
// Avoids allocating and zeroing tens or hundreds of megabytes in Router::setup() when most lattice cells
// never have routed copper nearby.
class LazyCounts {
 public:
  void init(std::size_t n) {
    chunks_.clear();
    chunks_.resize((n + kChunk - 1) >> kShift);
  }
  std::uint16_t get(std::size_t i) const {
    const std::uint16_t* p = chunks_[i >> kShift].get();
    return p ? p[i & (kChunk - 1)] : std::uint16_t{0};
  }
  void add_range(std::size_t base, std::size_t count, int delta) {
    std::size_t pos = 0;
    while (pos < count) {
      const std::size_t idx = base + pos;
      const std::size_t ci = idx >> kShift;
      const std::size_t off = idx & (kChunk - 1);
      const std::size_t take = std::min(count - pos, kChunk - off);
      auto& c = chunks_[ci];
      if (!c) {
        if (delta <= 0) {
          pos += take;
          continue;
        }
        c = std::make_unique<std::uint16_t[]>(kChunk);
      }
      std::uint16_t* p = c.get() + off;
      for (std::size_t k = 0; k < take; ++k) p[k] = static_cast<std::uint16_t>(p[k] + delta);
      pos += take;
    }
  }

 private:
  static constexpr std::size_t kShift = 9;  // 512 uint16_t entries (1 KB)
  static constexpr std::size_t kChunk = std::size_t{1} << kShift;
  std::vector<std::unique_ptr<std::uint16_t[]>> chunks_;
};

}  // namespace tmk::route
