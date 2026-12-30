// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "crules/engine.hpp"
#include "crules/parts.hpp"
#include "model/board.hpp"

using namespace tmk;
using namespace tmk::crules;

namespace {

model::Board make_minimal_board(int copper_layers = 4) {
  model::Board b;
  const char* names4[] = {"F.Cu", "In1.Cu", "In2.Cu", "B.Cu"};
  const char* names2[] = {"F.Cu", "B.Cu"};
  for (int i = 0; i < copper_layers; ++i) {
    model::LayerDef l;
    l.ordinal = i;
    l.copper_index = i;
    l.name = (copper_layers == 2) ? names2[i] : names4[i];
    b.layers.push_back(l);
    b.copper.push_back(i);
  }
  b.nets.push_back(model::Net{0, ""});
  b.nets.push_back(model::Net{1, "GND"});
  b.nets.push_back(model::Net{2, "+3V3"});
  b.nets.push_back(model::Net{3, "SW"});
  b.nets.push_back(model::Net{4, "FB"});
  b.nets.push_back(model::Net{5, "VIN"});
  return b;
}

int add_fp(model::Board& b, const std::string& ref, const std::string& val, const std::string& lib_id, Point pos,
           double angle = 0.0, bool back = false) {
  model::Footprint fp;
  fp.reference = ref;
  fp.value = val;
  fp.lib_id = lib_id;
  fp.pos = pos;
  fp.angle = angle;
  fp.back = back;
  const int fi = static_cast<int>(b.footprints.size());
  b.footprints.push_back(std::move(fp));
  return fi;
}

void add_pad(model::Board& b, int fi, const std::string& num, Point pos, model::NetId net = 0, const std::string& pinfunc = "") {
  model::Pad p;
  p.footprint = fi;
  p.number = num;
  p.pos = pos;
  p.size_x = mm_to_nm(0.5);
  p.size_y = mm_to_nm(0.5);
  p.copper = model::layer_bit(0);
  p.net = net;
  p.pinfunction = pinfunc;
  const int pi = static_cast<int>(b.pads.size());
  b.pads.push_back(std::move(p));
  b.footprints[static_cast<std::size_t>(fi)].pads.push_back(pi);
}

}  // namespace

TEST_CASE("Built-in KiCad part library parses and is well-formed", "[crules][parts]") {
  const PartLibrary& lib = builtin_part_library();
  const Catalogue& cat = builtin_catalogue();

  REQUIRE(lib.version == 1);
  REQUIRE(lib.parts.size() >= 8000);
  CHECK(!lib.symbols_commit.empty());
  CHECK(!lib.footprints_commit.empty());

  int total_keepouts = 0;
  int with_datasheet = 0;
  for (const auto& p : lib.parts) {
    INFO("part " << p.id);
    CHECK(!p.id.empty());
    CHECK(cat.index_of(p.category) >= 0);
    CHECK(!p.kicad_symbol.empty());
    if (!p.datasheet_url.empty()) ++with_datasheet;
    CHECK(!p.pins.empty());
    total_keepouts += static_cast<int>(p.keepouts.size());
  }
  CHECK(with_datasheet >= static_cast<int>(lib.parts.size() * 95 / 100));
  CHECK(total_keepouts >= 50);

  const PartSpec* esp = lib.find("ESP32-WROOM-32");
  REQUIRE(esp != nullptr);
  CHECK(esp->category == "rf_module");
  CHECK(esp->pins.size() == 39);
  REQUIRE(esp->pin("1") != nullptr);
  CHECK(esp->pin("1")->name == "GND");
  REQUIRE(esp->pin("2") != nullptr);
  CHECK(esp->pin("2")->name == "VDD");
  REQUIRE(!esp->keepouts.empty());
  CHECK(esp->keepouts[0].layers == "all");
  CHECK(esp->keepouts[0].tracks);
  CHECK(esp->keepouts[0].pour);
  REQUIRE(esp->exposed_pad.has_value());
  CHECK(esp->exposed_pad->pad == "39");

  const PartSpec* buck = lib.find("TPS62130");
  REQUIRE(buck != nullptr);
  CHECK(buck->category == "buck");
  REQUIRE(buck->pin("1") != nullptr);
  CHECK(buck->pin("1")->name == "SW");
  REQUIRE(buck->pin("5") != nullptr);
  CHECK(buck->pin("5")->name == "FB");
  REQUIRE(buck->limits.max_current_a.has_value());
  CHECK(*buck->limits.max_current_a == Catch::Approx(3.0));
}

TEST_CASE("Part library parser rejects malformed inputs", "[crules][parts]") {
  CHECK_THROWS(parse_part_library("not json"));
  CHECK_THROWS(parse_part_library(R"({"format":"wrong/1","parts":[]})"));
  CHECK_THROWS(parse_part_library(R"({"format":"tracemaker-part-library/1","parts":[{"id":"X","category":"buck","keepouts":[{"name":"k","layers":"bogus","disallow":["tracks"],"polygon_mm":[[0,0],[1,0],[1,1]]}]}]})"));
  CHECK_THROWS(parse_part_library(R"({"format":"tracemaker-part-library/1","parts":[{"id":"X","category":"buck","keepouts":[{"name":"k","layers":"all","disallow":["magic"],"polygon_mm":[[0,0],[1,0],[1,1]]}]}]})"));
  CHECK_THROWS(parse_part_library(R"({"format":"tracemaker-part-library/1","parts":[{"id":"X","category":"buck","keepouts":[{"name":"k","layers":"all","disallow":["tracks"],"polygon_mm":[[0,0],[1,0]]}]}]})"));
}

TEST_CASE("Deterministic part matching, pin enrichment, and rotated keep-out transform", "[crules][parts]") {
  const PartLibrary& lib = builtin_part_library();
  model::Board b = make_minimal_board(4);

  // KiCad-5 style footprint with NO pad pinfunction annotations on a TPS62130 buck converter
  const int u_buck = add_fp(b, "U1", "TPS62130RGT", "CustomLib:QFN16", Point{mm_to_nm(20), mm_to_nm(20)});
  add_pad(b, u_buck, "1", Point{mm_to_nm(19), mm_to_nm(19)}, 3);   // SW (empty pinfunction!)
  add_pad(b, u_buck, "5", Point{mm_to_nm(21), mm_to_nm(19)}, 4);   // FB (empty pinfunction!)
  add_pad(b, u_buck, "11", Point{mm_to_nm(21), mm_to_nm(21)}, 5);  // PVIN
  add_pad(b, u_buck, "15", Point{mm_to_nm(19), mm_to_nm(21)}, 1);  // PGND

  // ESP32-WROOM-32 rotated 90 degrees CCW on front side
  const int u_rf = add_fp(b, "U2", "ESP32-WROOM-32", "MyLib:ESP32_Module", Point{mm_to_nm(100), mm_to_nm(50)}, 90.0, false);
  add_pad(b, u_rf, "1", Point{mm_to_nm(95), mm_to_nm(50)}, 1);
  add_pad(b, u_rf, "2", Point{mm_to_nm(95), mm_to_nm(51)}, 2, "EXISTING_VDD");  // existing pinfunction must stay untouched

  // MPN property match takes precedence over generic value
  const int u_ldo = add_fp(b, "U3", "3V3_REG", "Package_TO_SOT_SMD:SOT-223-3_TabPin2", Point{mm_to_nm(50), mm_to_nm(50)});
  b.footprints[static_cast<std::size_t>(u_ldo)].properties.emplace_back("MPN", "AMS1117-3.3");
  add_pad(b, u_ldo, "1", Point{mm_to_nm(48), mm_to_nm(50)}, 1);
  add_pad(b, u_ldo, "2", Point{mm_to_nm(50), mm_to_nm(50)}, 2);
  add_pad(b, u_ldo, "3", Point{mm_to_nm(52), mm_to_nm(50)}, 5);

  // Generic package footprint (SOIC-8) with an unrelated op-amp value must NEVER falsely match a SOIC-8 part like MCP2551!
  add_fp(b, "U4", "OPA2314", "Package_SO:SOIC-8_3.9x4.9mm_P1.27mm", Point{mm_to_nm(70), mm_to_nm(50)});

  std::vector<PartMatch> matches;
  const model::Board enriched = enrich_board_pins(b, lib, &matches);

  REQUIRE(matches.size() == 3);
  CHECK(b.footprints[static_cast<std::size_t>(matches[0].footprint)].reference == "U1");
  CHECK(matches[0].part->id == "TPS62130");
  CHECK(matches[0].pins_enriched == 4);

  CHECK(b.footprints[static_cast<std::size_t>(matches[1].footprint)].reference == "U2");
  CHECK(matches[1].part->id == "ESP32-WROOM-32");
  CHECK(matches[1].pins_enriched == 1);  // pad 2 kept EXISTING_VDD

  CHECK(b.footprints[static_cast<std::size_t>(matches[2].footprint)].reference == "U3");
  CHECK(matches[2].part->id == "AMS1117-3.3");
  CHECK(matches[2].matched_by.rfind("mpn:", 0) == 0);

  // Check enriched pad pinfunctions
  CHECK(enriched.pads[0].pinfunction == "SW");
  CHECK(enriched.pads[1].pinfunction == "FB");
  CHECK(enriched.pads[4].pinfunction == "GND");
  CHECK(enriched.pads[5].pinfunction == "EXISTING_VDD");  // preserved!

  // Check transformed ESP32-WROOM-32 antenna keep-out polygon (90 deg CCW around (100, 50) mm)
  const auto kos = generate_part_keepouts(enriched, lib);
  REQUIRE(kos.size() == 1);
  CHECK(kos[0].zone.name == "tmk:PART:ESP32-WROOM-32:U2");
  CHECK(kos[0].zone.layers.size() == 4);  // "all" -> all 4 copper layers
  CHECK(kos[0].zone.keepout_tracks);
  CHECK(kos[0].zone.keepout_vias);
  CHECK(kos[0].zone.keepout_pour);
  REQUIRE(kos[0].zone.outline.size() == 1);
  REQUIRE(kos[0].zone.outline[0].size() == 4);
  // First vertex of ESP32-WROOM-32 keepout is (-24.0, -9.8) mm.
  // Rotated +90 deg CCW in KiCad y-down: (x*0 + y*1, -x*1 + y*0) = (-9.8, +24.0) mm -> (90.2, 74.0) mm!
  CHECK(nm_to_mm(kos[0].zone.outline[0][0].x) == Catch::Approx(90.2).margin(0.01));
  CHECK(nm_to_mm(kos[0].zone.outline[0][0].y) == Catch::Approx(74.0).margin(0.01));

  // Determinism: repeated calls give identical JSON output
  const std::string j1 = part_matches_json(enriched, lib, matches, kos).dump();
  std::vector<PartMatch> matches2;
  const model::Board enriched2 = enrich_board_pins(b, lib, &matches2);
  const std::string j2 = part_matches_json(enriched2, lib, matches2, generate_part_keepouts(enriched2, lib)).dump();
  CHECK(j1 == j2);

  // Pad-safety guard: if an electrical pad on F.Cu falls inside the keep-out polygon (e.g. shifted custom footprint),
  // F.Cu is skipped while the other 3 pad-free copper layers still enforce the keep-out!
  model::Board b_pad_in_ko = enriched;
  add_pad(b_pad_in_ko, u_rf, "99", Point{mm_to_nm(80), mm_to_nm(50)}, 2);  // inside rotated keep-out on F.Cu only
  const auto safe_kos = generate_part_keepouts(b_pad_in_ko, lib);
  REQUIRE(safe_kos.size() == 1);
  CHECK(safe_kos[0].zone.layers.size() == 3);  // F.Cu skipped, In1.Cu/In2.Cu/B.Cu kept!
}
