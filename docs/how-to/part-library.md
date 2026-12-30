---
status: current
code: [src/crules/parts.hpp, src/crules/parts.cpp, scripts/parts_library.py, scripts/parts_tui.py]
reviewed: 2026-12-30
---

# Extend the deterministic part library

TraceMaker ships with a compiled-in, offline **common-parts library** (`src/crules/parts_library.json`) built deterministically from the official KiCad symbol and footprint libraries (`kicad-symbols` + `kicad-footprints`) merged with datasheet-backed layout limits (`docs/part_library.yaml`).

No LLM or network call runs inside TraceMaker: every part entry is a strictly validated JSON record carrying exact pinouts, datasheet URLs, footprint-local keep-out polygons, exposed thermal-pad geometry, and electrical/layout limits.

## Inspecting and using the library

```bash
# List every built-in part (pin counts, keep-outs, exposed pads, Imax)
tracemaker parts

# Inspect one part's full KiCad pinout, keep-outs, and datasheet limits
tracemaker parts --show ESP32-WROOM-32

# Match parts on a board (shows pin enrichment + transformed board-space keep-outs)
tracemaker parts board.kicad_pcb --json part_matches.json

# Use a custom/extended part library JSON with `parts` or `rules`
tracemaker parts board.kicad_pcb --parts-library my_parts.json
tracemaker rules board.kicad_pcb --parts-library my_parts.json

# Enforce component rules + built-in part keep-outs during routing
tracemaker route board.kicad_pcb -o out.kicad_pcb --component-rules on
```

## Managing the library interactively (TUI)

TraceMaker includes a zero-dependency terminal UI (`scripts/parts_tui.py`) for browsing, searching, filtering, editing, validating, and importing parts into `src/crules/parts_library.json` or your own `--parts-library` file:

```bash
# Open the built-in library in the TUI
python3 scripts/parts_tui.py

# Or manage a project-local custom part library
python3 scripts/parts_tui.py --library my_parts.json
```

Key bindings inside the TUI: `/` search, `f` filter by category, `Tab` switch between part list and pinout/keep-out detail pane, `a` guided add, `e` edit part JSON in `$EDITOR`, `i` import & validate a JSON file (such as an AI-extracted draft), `d` delete, `m` test-match against a `.kicad_pcb` board, `v` validate all parts against `catalogue.json`, `p` export/copy the AI datasheet-extraction prompt below, and `s` save canonical JSON.

## Adding parts deterministically from KiCad libraries

If your part is already in KiCad's official `kicad-symbols` / `kicad-footprints` libraries:

1. Add an entry to `docs/part_library.yaml` naming its `kicad_symbol`, `kicad_footprint`, TraceMaker `category`, wildcard `match` patterns, and any datasheet limits.
2. Regenerate `src/crules/parts_library.json` from a local checkout of `kicad-symbols` and `kicad-footprints`:

```bash
python3 scripts/parts_library.py \
  --kicad-symbols /path/to/kicad-symbols \
  --kicad-footprints /path/to/kicad-footprints
```

3. Verify the library stays in sync with the YAML manifest and `src/crules/catalogue.json`:

```bash
python3 scripts/parts_library.py --check
```

## Using your own AI to extract a part from a PDF datasheet

When a component is **not** in the built-in library (or you want to extract per-part keep-outs, pinouts, and datasheet limits directly from a vendor PDF), you can use your own AI assistant offline to *draft* a validated JSON entry, review the cited datasheet pages yourself, and load it via `--parts-library my_parts.json` (or contribute it to `docs/part_library.yaml`).

TraceMaker's parser strictly validates the JSON schema and refuses unknown keys, invalid layer scopes, invalid disallow flags, or malformed polygons so broken drafts fail loudly instead of silently affecting layout.

### Copy-paste prompt for your AI assistant

Attach the component's official PDF datasheet (and optionally its `.kicad_mod` footprint file), then paste this prompt:

````markdown
You are extracting a deterministic PCB component specification for TraceMaker's
`tracemaker-part-library/1` format from the attached official datasheet (and
footprint file, if provided).

Rules you MUST follow:
1. Cite the exact datasheet document/revision and page/section/figure number for
   every extracted limit in `datasheet_limits.citation`.
2. NEVER invent, guess, or extrapolate values. If the datasheet does not state a
   keep-out polygon, thermal via grid, or current/voltage limit, OMIT that field.
3. All coordinates are in millimetres in KiCad's footprint-local y-down frame
   (origin = footprint anchor, +X right, +Y down). Only output `keepouts` when
   the datasheet or `.kicad_mod` gives explicit dimensions relative to a clear
   footprint reference.
4. Use ONLY valid TraceMaker categories:
   usb2, usb3_typec, ethernet, hdmi_dp, lvds, mipi_dphy, pcie, sata, ddr3,
   ddr4_lpddr4, sdr_sdram, qspi_flash, sd_sdio, crystal, oscillator,
   ic_decoupling, buck, boost, ldo, rf_module, chip_antenna, rf_line,
   shield_can, analog_frontend, power_path, motor_driver, esd_tvs,
   connector_general, mounting_hole, mains_hv, isolation, can, rs485, rs232,
   i2c, spi, jtag_swd, led, display_fpc, battery_charger, fuse, test_point.
5. For `keepouts`:
   - `layers` MUST be one of: "all", "same", "adjacent", "same_adjacent".
   - `disallow` entries MUST be a subset of:
     "tracks", "vias", "pads", "pour", "footprints".
   - `polygon_mm` MUST have at least 3 [x, y] numeric pairs.
6. For `pins`, list EVERY physical pin/pad (including exposed thermal pads) with
   its exact pin `number` (string), datasheet `name`, and KiCad electrical `type`
   (one of: power_in, power_out, input, output, bidirectional, tri_state,
   passive, open_collector, open_emitter, no_connect, unspecified).
7. Output ONLY valid, ASCII-only JSON matching the schema below, followed by a
   short verification checklist listing the exact datasheet page/figure for each
   extracted number so I can review it before trusting it.

Schema:
{
  "format": "tracemaker-part-library/1",
  "version": 1,
  "parts": [
    {
      "id": "<Exact MPN or part family ID>",
      "category": "<one valid category from rule 4>",
      "kicad_symbol": "<Library:Symbol if known, else empty string>",
      "kicad_footprint": "<Library:Footprint if known, else empty string>",
      "datasheet_url": "<Official datasheet URL>",
      "description": "<Short one-line part description>",
      "keywords": "<Space-separated keywords>",
      "match": {
        "value": ["<Wildcard patterns matching schematic Value/MPN, e.g. TPS62130*>"],
        "lib_id": ["<Wildcard patterns matching KiCad footprint lib_id, if part-specific>"]
      },
      "pins": [
        { "number": "1", "name": "<Pin name>", "type": "<KiCad electrical type>" }
      ],
      "exposed_pad": {
        "pad": "<Thermal pad number, omit whole object if none>",
        "size_mm": [0.0, 0.0]
      },
      "keepouts": [
        {
          "name": "<short_id>",
          "source": "<Datasheet section/figure or footprint>",
          "layers": "all",
          "disallow": ["tracks", "vias", "pads", "pour", "footprints"],
          "polygon_mm": [[x1, y1], [x2, y2], [x3, y3], [x4, y4]]
        }
      ],
      "datasheet_limits": {
        "citation": "<Vendor Part Datasheet Rev X, Section Y / Page Z>",
        "supply_v_min": 0.0,
        "supply_v_max": 0.0,
        "max_current_a": 0.0,
        "max_voltage_v": 0.0,
        "thermal_vias": { "count_min": 0, "drill_mm": 0.0, "pitch_mm": 0.0 },
        "rule_overrides": {}
      }
    }
  ]
}
````

### Verify your generated file before using it

Save the AI's JSON output as `my_parts.json`, double-check every number against the cited datasheet pages, and validate it with TraceMaker:

```bash
# 1. Strict schema parse & inspect the extracted pinout/limits
tracemaker parts --parts-library my_parts.json --show YOUR_PART_ID

# 2. Verify it matches the intended footprint(s) and transforms keep-outs correctly
tracemaker parts board.kicad_pcb --parts-library my_parts.json --json check.json
```

If you want to contribute the part to TraceMaker's built-in library, add it to `docs/part_library.yaml`, run `scripts/parts_library.py` against `kicad-symbols`/`kicad-footprints`, and open a pull request.
