// SPDX-License-Identifier: GPL-3.0-or-later
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

#include "core/platform.hpp"
#include "io/kicad/sch_backannotate.hpp"

namespace {

namespace fs = std::filesystem;

struct TempDir {
  fs::path dir;
  explicit TempDir(const std::string& tag) : dir(fs::temp_directory_path() / ("tmk_sch_ba_" + tag + "_" + std::to_string(tmk::platform::current_pid()))) {
    fs::create_directories(dir);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

std::string read_all(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

const char* kSampleSch = R"((kicad_sch
  (version 20231120)
  (generator "eeschema")
  (lib_symbols
    (symbol "Custom:MCU4"
      (symbol "MCU4_1_1"
        (pin bidirectional line (at -5.08 2.54 0) (length 2.54) (name "PA0") (number "1"))
        (pin bidirectional line (at -5.08 -2.54 0) (length 2.54) (name "PA1") (number "2"))
        (pin bidirectional line (at 5.08 2.54 180) (length 2.54) (name "PB0") (number "3"))
        (pin bidirectional line (at 5.08 -2.54 180) (length 2.54) (name "PB1") (number "4"))
      )
    )
    (symbol "Device:R"
      (symbol "R_1_1"
        (pin passive line (at 0 3.81 270) (length 1.27) (name "~") (number "1"))
        (pin passive line (at 0 -3.81 90) (length 1.27) (name "~") (number "2"))
      )
    )
  )
  (symbol (lib_id "Custom:MCU4") (at 50.8 50.8 0) (unit 1)
    (property "Reference" "U1" (at 50.8 45.72 0))
    (pin "1" (uuid "0001"))
    (pin "2" (uuid "0002"))
    (pin "3" (uuid "0003"))
    (pin "4" (uuid "0004"))
  )
  (wire (pts (xy 45.72 48.26) (xy 40.64 48.26)))
  (label "GPIO_A" (at 40.64 48.26 180))
  (label "GPIO_B" (at 45.72 53.34 180))
  (symbol (lib_id "Device:R") (at 80 50 0) (unit 1)
    (property "Reference" "R1" (at 82 50 0))
    (pin "1" (uuid "0011"))
    (pin "2" (uuid "0012"))
  )
  (wire (pts (xy 55.88 48.26) (xy 65 48.26)))
  (wire (pts (xy 55.88 53.34) (xy 65 53.34)))
)
)";

}  // namespace

TEST_CASE("schematic back-annotation swaps exclusive labels, flips symmetric passives, and skips unlabeled wires", "[io][pin_swap]") {
  TempDir td("basic");
  const fs::path sch = td.dir / "top.kicad_sch";
  const fs::path rep = td.dir / "swaps.json";
  {
    std::ofstream f(sch, std::ios::binary);
    f << kSampleSch;
  }
  {
    std::ofstream f(rep, std::ios::binary);
    f << R"({
      "swaps": [
        {"footprint": "U1", "pad_a": "1", "pad_b": "2", "net_a_before": "GPIO_A", "net_b_before": "GPIO_B"},
        {"footprint": "R1", "pad_a": "1", "pad_b": "2", "net_a_before": "N1", "net_b_before": "N2"},
        {"footprint": "U1", "pad_a": "3", "pad_b": "4", "net_a_before": "W1", "net_b_before": "W2"}
      ]
    })";
  }

  const auto swaps = tmk::io::kicad::read_swap_report(rep.string());
  REQUIRE(swaps.size() == 3);

  // Dry run must leave the file byte-identical.
  const auto dry = tmk::io::kicad::backannotate_schematics({sch.string()}, swaps, /*dry_run=*/true);
  CHECK(dry.applied_label_swaps == 1);
  CHECK(dry.applied_passive_flips == 1);
  CHECK(dry.skipped.size() == 1);
  CHECK(dry.modified_files.size() == 1);
  CHECK(read_all(sch) == std::string(kSampleSch));

  // Real run applies the two lossless edits and leaves untouched text intact.
  const auto res = tmk::io::kicad::backannotate_schematics({sch.string()}, swaps, /*dry_run=*/false);
  CHECK(res.applied_label_swaps == 1);
  CHECK(res.applied_passive_flips == 1);
  CHECK(res.skipped.size() == 1);
  CHECK(res.modified_files.size() == 1);

  const std::string after = read_all(sch);
  CHECK(after.find(R"((label "GPIO_B" (at 40.64 48.26 180)))") != std::string::npos);
  CHECK(after.find(R"((label "GPIO_A" (at 45.72 53.34 180)))") != std::string::npos);
  CHECK(after.find(R"((symbol (lib_id "Device:R") (at 80 50 180) (unit 1))") != std::string::npos);
  // Untouched header/wires remain verbatim.
  CHECK(after.find(R"((wire (pts (xy 55.88 48.26) (xy 65 48.26))))") != std::string::npos);
}
