// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// `tracemaker build` (doc 18 §23 H9, D202): one command from a board whose parts are parked (as after "update PCB from
// schematic") to a judged module. Board setup (outline, keep-in, planes), placement (tracemaker-place), routing
// (tracemaker route), the silkscreen tidy pass and KiCad's DRC, each a separate command it runs in turn; their logs and a
// summary (build.json) go to the output folder.
#include <string>

namespace tmk::app {

struct BuildOptions {
  std::string board;              // input .kicad_pcb (its .kicad_pro, .kicad_dru and .kicad_sch are used from next to it)
  std::string out_dir;            // output folder: <stem>.kicad_pcb (the result), the steps' files and build.json
  // Board setup. outline_w/h > 0: an Edge.Cuts rectangle of that size centred on footprint `centre` (locked), replacing nothing
  // (the input must have no closed outline). keep_in_mm > 0: strips that keep footprints out, this wide, inside the outline.
  double outline_w = 0, outline_h = 0;
  std::string centre;
  double keep_in_mm = 0;
  std::string planes;             // "F.Cu=GND,In1.Cu=GND,B.Cu=GND": one zone per layer over the outline, solid pad connection
  double plane_inset_mm = 0.25, plane_clearance_mm = 0.15, plane_min_width_mm = 0.127;
  // Placement and routing (the settings of bench/records/som-c1-2026-12 and M28).
  std::string netlist;            // pin types (empty: <stem>.net next to the board when it exists)
  std::string rf_nets = "auto";   // "" = none
  std::string no_tracks_on;       // e.g. In1.Cu: keep a plane layer whole
  double place_time_s = 1800;     // the routability loop's time stop
  long place_route_work = 3'000'000;
  long route_work = 50'000'000;
  double route_time_s = 600;
  int decap_hold_pct = 1500;      // tracemaker-place --decap-hold-pct
  int threads = 16;
  std::string place_args, route_args;  // extra options for the placement and routing steps (one string each, shell words)
  int seed = 1;
  bool silk = true;
  bool drc = true;                // kicad-cli pcb drc --refill-zones --schematic-parity (skipped when kicad-cli is missing)
  std::string self;               // this executable (to find tracemaker-place next to it)
};

// Returns the exit code: 0 the module passes KiCad's DRC (0 unconnected, 0 errors, parity 0) or DRC was not run and every step
// succeeded; 2 a step failed or the DRC found problems; 1 bad options.
int cmd_build(const BuildOptions& o);

}  // namespace tmk::app
