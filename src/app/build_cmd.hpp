// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// `tracemaker build` (doc 18 §23 H9, D202): one command from a board whose parts are parked (as after "update PCB from
// schematic") to a judged module. Board setup (outline, keep-in, planes), placement (tracemaker-place), routing
// (tracemaker route), the silkscreen tidy pass and KiCad's DRC, each a separate command it runs in turn; their logs and a
// summary (build.json) go to the output folder.
#include <string>

namespace tmk::app {

// What `tracemaker build` does, from its command line (main.cpp).
struct BuildOptions {
  std::string board;              // input .kicad_pcb (its .kicad_pro, .kicad_dru and .kicad_sch are used from next to it)
  std::string out_dir;            // output folder: <stem>.kicad_pcb (the result), the steps' files and build.json
  // Board setup. outline_w/h > 0: an Edge.Cuts rectangle of that size centred on footprint `centre` (locked), replacing nothing
  // (the input must have no closed outline). keep_in_mm > 0: strips that keep footprints out, this wide, inside the outline.
  double outline_w = 0;            // outline width, mm (0: keep the board's own outline)
  double outline_h = 0;            // outline height, mm
  std::string centre;              // reference of the footprint the outline is centred on
  double keep_in_mm = 0;           // width of the keep-in strips, mm (0: none)
  std::string planes;             // "F.Cu=GND,In1.Cu=GND,B.Cu=GND": one zone per layer over the outline, solid pad connection
  double plane_inset_mm = 0.25;     // plane outline inset from the board edge, mm
  double plane_clearance_mm = 0.15;  // the planes' zone clearance, mm
  double plane_min_width_mm = 0.127;  // the planes' minimum width, mm
  // Placement and routing (the settings of bench/records/som-c1-2026-12 and M28).
  std::string netlist;            // pin types (empty: <stem>.net next to the board when it exists)
  std::string rf_nets = "auto";   // "" = none
  std::string no_tracks_on;       // e.g. In1.Cu: keep a plane layer whole
  double place_time_s = 1800;     // the routability loop's time stop
  long place_route_work = 3'000'000;  // work per route check in the routability loop (tracemaker-place --route-check)
  long route_work = 50'000'000;   // the routing step's work budget (tracemaker route --work)
  double route_time_s = 600;      // the routing step's time stop
  int decap_hold_pct = 1500;      // tracemaker-place --decap-hold-pct
  int threads = 16;               // threads for placement and routing
  std::string place_args;         // extra options for the placement step (shell words)
  std::string route_args;         // extra options for the routing step (shell words)
  int seed = 1;                   // seed for placement and routing
  bool silk = true;               // run the silkscreen tidy pass
  bool drc = true;                // kicad-cli pcb drc --refill-zones --schematic-parity (skipped when kicad-cli is missing)
  std::string self;               // this executable (to find tracemaker-place next to it)
};

// Returns the exit code: 0 the module passes KiCad's DRC (0 unconnected, 0 errors, parity 0) or DRC was not run and every step
// succeeded; 2 a step failed or the DRC found problems; 1 bad options.
int cmd_build(const BuildOptions& o);

}  // namespace tmk::app
