// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Silkscreen tidy pass (doc 18 §23 H10, D202): after placement, each footprint's reference designator on a silkscreen
// layer is moved off pads, other silkscreen and other text, and kept inside the board; where no place fits it is hidden,
// and the report names it. Only the reference property's position, angle and visibility change (rule 8: everything else
// round-trips). Text boxes are estimated from the font size (KiCad's stroke font), so the pass keeps a margin.
#include <string>
#include <vector>

#include "io/kicad/board_reader.hpp"

namespace tmk::passes {

// How the tidy pass searches for a free place for each reference.
struct SilkOptions {
  Coord gap = 150'000;         // between the text box and the part's body or pads when it is placed beside them
  Coord margin = 150'000;      // clearance from the text box to pads, other silkscreen, other text and the board edge
  double advance = 1.05;       // estimated glyph advance as a fraction of the font width (KiCad's stroke font)
  double height = 1.3;         // estimated text box height as a fraction of the font height (KiCad's box is taller than the glyphs)
  bool hide_when_stuck = true;  // no free place: hide the text (named in the report); false leaves it where it is
};

// One reference the pass changed, or could not place.
struct SilkChange {
  std::string ref;     // the footprint's reference designator
  std::string action;  // "moved", "hidden", "stuck" (no place and not hidden)
  double x_mm = 0;     // the text's new position, mm (board coordinates)
  double y_mm = 0;     // the text's new position, mm (board coordinates)
  double angle = 0;    // the text's new angle, degrees
};

// What the tidy pass did: counts, and one entry per reference it changed or could not place.
struct SilkResult {
  int checked = 0;  // references on a silkscreen layer, visible
  int clear = 0;    // already clear where they were
  int moved = 0;    // moved to a free place
  int hidden = 0;   // hidden: no free place
  int stuck = 0;    // no free place, left as they were (hide_when_stuck off)
  int skipped = 0;  // left alone: on the back side, or at an angle that is not a multiple of 90 degrees
  std::vector<SilkChange> changes;  // the moved, hidden and stuck references, in footprint order
};

// Edits `lb.doc` in place (`lb.board` is not updated: read the document again for a model of the result).
SilkResult tidy_references(io::LoadedBoard& lb, const SilkOptions& opt = {});

}  // namespace tmk::passes
