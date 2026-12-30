// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Placement legality (design doc 04 §3 D/E): exact integer tests of courtyards, through-hole obstacles, the
// board outline, keepouts and pad-to-edge clearance, plus a bucket index of placed parts and a conservative
// occupancy raster used as a fast path by the legaliser.
#include <cstdint>
#include <vector>

#include "index/uniform_grid.hpp"
#include "place/problem.hpp"

namespace tmk::place {

struct Placement {
  std::vector<Point> pos;           // footprint origin per part
  std::vector<std::uint8_t> rot;    // rotation index per part (angle0 + 90° * rot)

  static Placement initial(const Problem& p);  // every part where the board has it
  Point pin(const Problem& p, int pin_index) const {
    const Pin& q = p.pins[z(pin_index)];
    return pos[z(q.part)] + q.off[rot[z(q.part)]];
  }
};

// Exact test with translation (no copies): same semantics as geom::closer_than(a + da, b + db, clearance).
bool closer(const Shape& a, Point da, const Shape& b, Point db, Coord clearance);
// Copper clearance violation between two copper shapes (different nets, shared layer, max of the two needs).
bool copper_conflict(const CopperShape& a, Point pa, const CopperShape& b, Point pb);

inline constexpr Coord kThroughMargin = 100'000;   // through obstacle vs courtyard on the other side
inline constexpr Coord kThroughThrough = 250'000;  // through obstacle vs through obstacle

class Legality {
 public:
  explicit Legality(const Problem& p);

  // Board test (outline, cut-outs, keepouts, pad-to-edge clearance); independent of other parts.
  // `lenient`: pads only need to be inside the outline, without the copper-to-edge clearance.
  bool inside_ok(int part, Point pos, int rot, bool lenient = false) const;
  // Exact test of two parts.
  bool pair_conflict(int a, Point pa, int ra, int b, Point pb, int rb) const;
  // M24 (D192): the parts of pair_conflict a kept overlap is judged by. `hard_conflict`: holes and copper only (what KiCad
  // reports by position: clearance, shorts, holes in courtyards). `courtyards_overlap`: the courtyards really intersect,
  // without the courtyard clearance (what KiCad reports as a courtyard overlap between the two footprints).
  bool hard_conflict(int a, Point pa, int ra, int b, Point pb, int rb) const;
  bool courtyards_overlap(int a, Point pa, int ra, int b, Point pb, int rb) const;

  // Index of placed parts (all parts present after reset).
  void reset(const Placement& pl);
  void clear();
  void insert(int part, Point pos, int rot);
  void remove(int part);
  bool present(int part) const { return present_[z(part)] != 0; }
  Point pos(int part) const { return pos_[z(part)]; }
  int rot(int part) const { return rot_[z(part)]; }
  // First placed part that conflicts with `part` at (pos, rot), skipping `part` itself and skip1/skip2; -1 if none.
  int find_conflict(int part, Point pos, int rot, int skip1 = -1, int skip2 = -1) const;
  // Every placed part that conflicts (sorted).
  void conflicts(int part, Point pos, int rot, std::vector<int>& out) const;
  bool legal(int part, Point pos, int rot, int skip1 = -1, int skip2 = -1) const {
    return inside_ok(part, pos, rot) && find_conflict(part, pos, rot, skip1, skip2) < 0;
  }
  // Placed parts whose bodies are within `margin` of the box.
  void neighbours(const Box& box, std::vector<int>& out) const;

 private:
  struct PolyBand {
    Box box;
    bool is_rect = false;
    Coord oy = 0;
    int shift = 0, nbands = 0;
    std::vector<std::uint32_t> start, edges;
    void build(const std::vector<Point>& poly);
    bool contains(Point q, const std::vector<Point>& poly) const;
  };
  enum class Test { All, Hard, Courtyards };
  bool pair_test(int a, Point pa, int ra, int b, Point pb, int rb, Test t) const;
  bool in_board(Point q) const;
  void cells_of(const Box& b, int& cx0, int& cy0, int& cx1, int& cy1) const;
  const Problem& p_;
  Coord cell_ = 2'000'000;
  index::FastDivU64 cell_div_;
  Coord ox_ = 0, oy_ = 0;
  int nx_ = 1, ny_ = 1;
  std::vector<std::vector<int>> cells_;
  std::vector<Point> pos_;
  std::vector<std::uint8_t> rot_, present_;
  mutable std::vector<std::uint32_t> stamp_;
  mutable std::uint32_t epoch_ = 0;
  // Board edge segments in a bucket grid.
  std::vector<Shape> segs_;
  std::size_t edge_segs_ = 0;  // segs_[0, edge_segs_) are Edge.Cuts, the rest Margin
  std::vector<std::vector<int>> seg_cells_;
  std::vector<std::vector<int>> fixed_cells_;  // Problem::fixed_copper in the same grid
  PolyBand outline_band_;
  std::vector<PolyBand> cutout_bands_;
  Coord reach_ = 0;                            // neighbour search inflation (largest clearance of any kind)
};

// Conservative occupancy raster per side (cell 0.05–0.1 mm). `free()` returning true proves that the part is
// legal against the board and every part in the raster; false means "maybe illegal" (run the exact test).
class Raster {
 public:
  Raster(const Problem& p, Coord cell);
  void add(int part, Point pos, int rot, int delta);  // delta = +1 insert, -1 remove
  bool free(int part, Point pos, int rot) const;            // summed-area tables: O(shapes) per call
  bool free_reference(int part, Point pos, int rot) const;  // cell scan (reference path for tests)
  Coord cell() const { return h_; }
  // Fraction of cells inside the board on side s (for diagnostics).
  double inside_fraction(int side) const;

 private:
  bool in_bounds(const Box& b) const {
    return b.x0 >= ox_ && b.y0 >= oy_ && b.x1 >= b.x0 && b.y1 >= b.y0 && b.x1 < max_x_ && b.y1 < max_y_;
  }
  bool range(const Box& b, int& x0, int& y0, int& x1, int& y1) const;
  bool any(const std::vector<std::uint16_t>& g, const Box& b) const;
  bool any_sat(const std::vector<std::int32_t>& sat, const Box& b) const;
  void build_sat(const std::vector<std::uint16_t>& g, std::vector<std::int32_t>& sat) const;
  void build_sat_from(const std::vector<std::uint16_t>& g, std::vector<std::int32_t>& sat, int start_y) const;
  bool free_sat(int part, Point pos, int rot) const;
  bool free_impl(int part, Point pos, int rot, bool sat) const;
  int bump(std::vector<std::uint16_t>& g, const Box& b, int delta);
  const Problem& p_;
  Coord h_;
  index::FastDivU64 h_div_;
  Coord ox_ = 0, oy_ = 0;
  Coord max_x_ = 0, max_y_ = 0;
  Coord infl_ = 0, tinfl_ = 0, cinfl_ = 0;
  int nx_ = 0, ny_ = 0;
  std::vector<std::uint16_t> blocked_[2];  // static: not entirely inside the board
  std::vector<std::uint16_t> keep_[2];     // static: touched by a footprint keepout on that side
  std::vector<std::uint16_t> occ_[2];      // courtyard and through-obstacle boxes of placed parts
  std::vector<std::uint16_t> fixed_[2];    // static: fixed board copper boxes
  std::vector<std::int32_t> sat_blocked_[2], sat_keep_[2], sat_fixed_[2];  // summed-area tables (cell != 0)
  mutable std::vector<std::int32_t> sat_occ_[2];           // rebuilt lazily from min dirty row after add()
  mutable int occ_dirty_y_[2] = {0, 0};
  bool has_keep_[2] = {false, false};
  bool has_fixed_[2] = {false, false};
  bool has_occ_[2] = {false, false};
};

// Every conflict in a placement (for the final report and tests): movable-involved pairs and parts outside.
struct Violations {
  int overlaps = 0;          // conflicting pairs with at least one movable part
  int fixed_overlaps = 0;    // pairs of fixed parts (pre-existing, not ours)
  int outside = 0;           // movable parts failing inside_ok
  int fixed_outside = 0;
  std::vector<std::pair<int, int>> pairs;
  std::vector<int> outside_parts;
};
Violations check_all(const Problem& p, const Placement& pl);
// M24 (D192): the pairs of check_all whose courtyards really overlap and whose holes and copper are clear (normalised a < b,
// sorted): the input overlaps a closure move may keep.
std::vector<std::pair<int, int>> keepable_pairs(const Problem& p, const Placement& pl);

}  // namespace tmk::place
