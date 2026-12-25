// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Netlist views of a board for component recognition (doc 15 §3.1 "Topology", §8.0 topology detectors): pads per
// net, nets per footprint, part kinds from reference letters, and the decoupling-capacitor ties of decision D25.
// Every list is in ascending index order so results never depend on hash order (CLAUDE.md rule 2).
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "model/board.hpp"

namespace tmk::crules {

using geom::Point;

class BoardIndex {
 public:
  explicit BoardIndex(const model::Board& b);

  const model::Board& board() const { return b_; }
  const std::vector<int>& net_pads(model::NetId n) const { return net_pads_[static_cast<std::size_t>(n)]; }
  // Distinct nets (non-zero) on a footprint's pads, ascending.
  const std::vector<model::NetId>& fp_nets(int fi) const { return fp_nets_[static_cast<std::size_t>(fi)]; }
  // Footprints with a pad on the net, ascending.
  std::vector<int> parts_on(model::NetId n) const;
  // First pad (ascending index) of footprint `fi` on net `n`, or -1.
  int pad_on(int fi, model::NetId n) const;
  const std::string& letters(int fi) const { return letters_[static_cast<std::size_t>(fi)]; }
  const std::string& net_name(model::NetId n) const { return b_.nets[static_cast<std::size_t>(n)].name; }
  int pad_count(int fi) const;  // pads with a net or copper (mechanical NPTH excluded)

  bool ground(model::NetId n) const { return n > 0 && ground_[static_cast<std::size_t>(n)] != 0; }
  bool supply(model::NetId n) const { return n > 0 && supply_[static_cast<std::size_t>(n)] != 0; }  // not ground
  // The net reaches an IC pad whose pin type is power_in or power_out (ground nets included: callers exclude them).
  bool power_pin(model::NetId n) const { return n > 0 && power_pin_[static_cast<std::size_t>(n)] != 0; }
  // Neither ground nor supply.
  bool signal(model::NetId n) const { return n > 0 && !ground(n) && !supply(n); }

  bool is_ic(int fi) const;         // U*, IC* (D25's definition)
  static bool ic_reference(const std::string& ref);  // the same test on a reference
  bool is_regulator_ref(int fi) const;  // U*, IC*, VR*, REG*, PS*
  bool is_cap(int fi) const;        // C* with exactly two terminals (D202: paste-only pads, as in KiCad's 0201, do not count)
  // A footprint's pads with copper or a net, ascending (paste-only and silk-only pads are left out).
  std::vector<int> terminals(int fi) const;
  bool is_series(int fi) const;     // two-pad R*, FB*, L*, RN? (series element for net walks)
  bool is_connector(int fi) const;  // J*, P*, CN*, CON*, USB*, XS* followed by a digit (doc 04 connectors)
  bool has_pin_names() const { return has_pin_names_; }

 private:
  const model::Board& b_;
  std::vector<std::vector<int>> net_pads_;
  std::vector<std::vector<model::NetId>> fp_nets_;
  std::vector<std::string> letters_;
  std::vector<std::uint8_t> ground_, supply_, power_pin_;
  bool has_pin_names_ = false;
};

// Decision D25 (doc 04 §2): a two-pad capacitor (C*) between a supply net and a ground net is tied to the nearest
// pad, in the input placement, of an IC (U*, IC*) on the same supply; ties keep the lowest pad index.
// `usable(fp)` filters footprints (the placer passes "has a part"). With `generalised` (doc 15 ic_decoupling),
// the supply may also be an analog supply/reference name (VREF, AREF, VCAP, ...) or a net that reaches an IC pad
// whose pin name is a supply pin, and the ground may be a net reaching an IC ground pin by name.
// Explicit decoupling binding from `--rules-override` (`"bind": {"C1": "U2"}` or `{"C1": "U2.8"}`, issue #113):
// ties `cap_ref` to `ic_ref` (nearest supply pin on that IC, or the named pad number when `ic_pad` is non-empty).
struct DecapBind {
  std::string cap_ref;
  std::string ic_ref;
  std::string ic_pad;
};
struct DecapTie {
  int cap_fp = -1;
  int cap_pad = -1;   // the capacitor's supply pad
  int ic_pad = -1;    // the IC pad it is tied to
};
// `pin_types` (doc 18 §23 H2, D202): in the name-based mode, a net that is not ground-like and reaches an IC pin of type power_in or
// power_out (the pads' pintype: the board's, or a netlist's via io::apply_pin_types) is a supply too.
std::vector<DecapTie> decap_ties(const model::Board& b, const std::function<bool(int)>& usable, bool generalised,
                                 bool pin_types = false, const std::vector<DecapBind>& binds = {});

// Decision D171 (issue #55, doc 04 §2): re-tie the capacitors whose input position carries no intent
// (`unplaced(cap_fp)`: a pile from a schematic import, or parts dropped beside the board) to the IC (U*, IC*)
// supply pads of their net, spread instead of nearest. Nearest-in-the-input sends a whole pile to the pins that
// face it: all the caps of a 128-pin chip on one side, over that side's escapes. Each unplaced cap goes to the pad
// of its supply net with the fewest caps tied to it so far, the caps the designer placed counted first; among
// equally loaded pads the order is the bit-reversed index of the pad list (van der Corput), so any number of caps
// lands evenly round the package and across the ICs on that net rather than on its first pins. Ties of placed
// caps are kept. Returns the number of ties changed.
int spread_unplaced_decaps(const model::Board& b, std::vector<DecapTie>& ties, const std::function<bool(int)>& usable,
                           const std::function<bool(int)>& unplaced, const std::vector<DecapBind>& binds = {});

}  // namespace tmk::crules
