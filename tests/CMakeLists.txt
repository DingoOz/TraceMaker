find_package(Catch2 3 REQUIRED)
include(Catch)

find_package(nlohmann_json 3 REQUIRED)
add_executable(tm_tests test_units.cpp test_rng.cpp test_gpu.cpp test_sexpr.cpp test_kicad_io.cpp test_rules.cpp test_netlist.cpp test_geom.cpp test_escape.cpp test_diff_pair.cpp test_plane_smd.cpp test_design_rules.cpp test_rule_geometry.cpp test_rule_layer_context.cpp test_layer_limits.cpp test_layer_dir.cpp test_soft_zones.cpp test_refill.cpp test_work_profile.cpp test_txn.cpp test_bus.cpp test_passes.cpp test_srj.cpp test_tui.cpp test_advice.cpp test_stall.cpp test_return_path.cpp test_footprint_check.cpp test_critical.cpp test_session.cpp test_kicad_measured_shapes.cpp test_report.cpp test_pour.cpp test_causes.cpp test_fit_rules.cpp test_tuning_profiles.cpp test_length.cpp test_coupling.cpp test_flashing.cpp test_last_mile.cpp test_cut_test.cpp test_escape_proof.cpp test_repair.cpp test_power_width.cpp test_unrippable.cpp test_nogoods.cpp test_tight_fit.cpp test_via_retry.cpp test_routing_features.cpp test_sch_backannotate.cpp test_polish_features.cpp test_hs_pi.cpp test_fab_presets.cpp test_layout_rules.cpp)
target_link_libraries(tm_tests PRIVATE tm::core tm::gpu tm::sexpr tm::model tm::io tm::geom tm::drc tm::route tm::passes tm::app_route tm::advice tm::session tm::analysis tm::crules tm::app_tui tm::report nlohmann_json::nlohmann_json Catch2::Catch2WithMain)
target_compile_definitions(tm_tests PRIVATE TM_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
tm_set_warnings(tm_tests)
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/test-results)
catch_discover_tests(tm_tests REPORTER junit OUTPUT_DIR ${CMAKE_BINARY_DIR}/test-results OUTPUT_SUFFIX .xml)

# Integration: edited boards must read identically in KiCad (Docker) and TraceMaker.
add_test(NAME kicad_edit_roundtrip COMMAND bash ${PROJECT_SOURCE_DIR}/tests/integration/edit_roundtrip.sh $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration)
set_tests_properties(kicad_edit_roundtrip PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 600)
add_test(NAME kicad_drc_parity COMMAND bash ${PROJECT_SOURCE_DIR}/tests/integration/drc_parity.sh $<TARGET_FILE:tracemaker>)
set_tests_properties(kicad_drc_parity PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 1200)
add_test(NAME kicad_drc_broken_parity COMMAND bash ${PROJECT_SOURCE_DIR}/tests/integration/drc_broken_parity.sh $<TARGET_FILE:tracemaker>)
set_tests_properties(kicad_drc_broken_parity PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 1800)
add_test(NAME drc_zone_index COMMAND bash ${PROJECT_SOURCE_DIR}/tests/integration/drc_zone_index.sh $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/drc_zone_index)
set_tests_properties(drc_zone_index PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration" TIMEOUT 1800)  # 9 minutes under asan
add_test(NAME global_route COMMAND bash ${PROJECT_SOURCE_DIR}/tests/integration/global_route.sh $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/global_route)
set_tests_properties(global_route PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration;route" TIMEOUT 1800)
add_test(NAME record_replay COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/record_replay.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/replay)
set_tests_properties(record_replay PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration" TIMEOUT 600)

# Python bindings: read, route, DRC and emit-items through the `tracemaker` module (skips if it was not built).
if(NOT Python_EXECUTABLE)
  set(Python_EXECUTABLE python3)  # bindings disabled: the test runs only to report the skip
endif()
add_test(NAME python_bindings COMMAND ${Python_EXECUTABLE} ${PROJECT_SOURCE_DIR}/bindings/test_bindings.py ${CMAKE_BINARY_DIR}/python $<TARGET_FILE:tracemaker>)
set_tests_properties(python_bindings PROPERTIES SKIP_RETURN_CODE 77 LABELS "python;integration" TIMEOUT 600)

# KiCad PCM package: build the archive and check its layout and metadata.
add_test(NAME pcm_package COMMAND sh -c "python3 '${PROJECT_SOURCE_DIR}/scripts/make_pcm_package.py' --out '${CMAKE_BINARY_DIR}/pcm-test' && python3 '${PROJECT_SOURCE_DIR}/scripts/validate_pcm.py' '${CMAKE_BINARY_DIR}/pcm-test/tracemaker-${PROJECT_VERSION}.zip'")
set_tests_properties(pcm_package PROPERTIES LABELS "kicad" TIMEOUT 120)
add_test(NAME pcm_package_bundled COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/pcm_bundled.py $<TARGET_FILE:tracemaker> $<TARGET_FILE:tracemaker-place> ${CMAKE_BINARY_DIR}/integration/pcm_bundled)
set_tests_properties(pcm_package_bundled PROPERTIES LABELS "kicad;integration" TIMEOUT 300)
add_test(NAME length_tuning COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/length_tuning.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/length)
set_tests_properties(length_tuning PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 600)

# Component-rule catalogue: the committed JSON matches docs/component_rules.yaml and the rule ids in doc 15 (doc 15 §9.1 L0).
add_test(NAME crules_catalogue_sync COMMAND python3 ${PROJECT_SOURCE_DIR}/scripts/crules_catalogue.py --check)
set_tests_properties(crules_catalogue_sync PROPERTIES SKIP_RETURN_CODE 77 LABELS "crules" TIMEOUT 60)
# Deterministic KiCad part library: committed JSON matches docs/part_library.yaml and catalogue categories/rules.
add_test(NAME crules_parts_sync COMMAND python3 ${PROJECT_SOURCE_DIR}/scripts/parts_library.py --check)
set_tests_properties(crules_parts_sync PROPERTIES SKIP_RETURN_CODE 77 LABELS "crules" TIMEOUT 60)
add_test(NAME crules_parts_tui COMMAND python3 ${PROJECT_SOURCE_DIR}/scripts/parts_tui.py --self-test)
set_tests_properties(crules_parts_tui PROPERTIES LABELS "crules" TIMEOUT 60)
# Component rules in routing: generated keep-outs honoured, never written into the output, sidecar .kicad_dru written.
add_test(NAME crules_route COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/crules_route.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/crules)
set_tests_properties(crules_route PROPERTIES SKIP_RETURN_CODE 77 LABELS "crules;integration" TIMEOUT 600)
add_test(NAME crules_dru_parses COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/crules_dru_parses.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/crules_dru)
set_tests_properties(crules_dru_parses PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 900)
add_test(NAME crules_two_stage COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/crules_two_stage.py $<TARGET_FILE:tracemaker-place> ${CMAKE_BINARY_DIR}/integration/crules_two_stage)
set_tests_properties(crules_two_stage PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration" TIMEOUT 3600)
# Reachability pre-check: every "unreachable" verdict re-checked by the full A* (skips without fixtures).
add_test(NAME reach_verify COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/reach_verify.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/reach_verify)
set_tests_properties(reach_verify PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;integration" TIMEOUT 600)
add_test(NAME late_reach_verify COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/late_reach_verify.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/late_reach_verify)
set_tests_properties(late_reach_verify PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;integration" TIMEOUT 600)
# Determinism across thread counts (N3, D47): the same --work portfolio at 1, 2 and 4 threads gives identical bytes.
add_test(NAME thread_determinism COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/thread_determinism.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/thread_determinism)
set_tests_properties(thread_determinism PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;integration" TIMEOUT 3600 PROCESSORS 4)
# Coupled differential pairs (M12, D50): a USB hub's five pairs routed coupled, deterministic, KiCad-clean.
add_test(NAME diff_pair COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/diff_pair.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/diff_pair)
set_tests_properties(diff_pair PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;kicad;integration" TIMEOUT 3600)
# Plane-aware routing of an all-SMD board (doc 05 §26): defaults vs. --soft-zones --via-in-pad --keep-vias-off-pads
# --first-nets on the synthetic tests/boards/plane_smd; KiCad's DRC when kicad-cli is on the PATH.
add_test(NAME plane_smd COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/plane_smd.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/plane_smd)
set_tests_properties(plane_smd PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;integration" TIMEOUT 600)
# Custom rules the router cannot apply are named in the route log (doc 05 §27).
add_test(NAME route_rule_warnings COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/route_rule_warnings.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/route_rule_warnings)
set_tests_properties(route_rule_warnings PROPERTIES LABELS "route;integration" TIMEOUT 120)
# `tracemaker build` (doc 18 §23 H9, D202): setup, place, route and silkscreen of a parked board in one command; deterministic.
add_test(NAME build_cmd COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/build_cmd.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/build_cmd)
set_tests_properties(build_cmd PROPERTIES LABELS "route;place;integration" TIMEOUT 600)
# The options screen and `route --config` (D89): scripted keys, a pseudo-terminal session, file against typed options.
add_test(NAME tui_options COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/tui_options.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/tui_options)
set_tests_properties(tui_options PROPERTIES LABELS "integration" TIMEOUT 300)
# Frozen KiCad 10 custom-rule item/pair multisets (expected.json names the judging version); normal runs do not require KiCad.
add_test(NAME rule_parity COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/rule_parity/run.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/rule_parity)
set_tests_properties(rule_parity PROPERTIES LABELS "integration;rules" TIMEOUT 300)
# Copper against the outline at zero clearance, per shape, against frozen KiCad 10.0.6 counts (issue #42, D120); normal runs do not require KiCad.
add_test(NAME edge_touch COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/edge_touch/run.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/edge_touch)
set_tests_properties(edge_touch PROPERTIES LABELS "integration;rules" TIMEOUT 300)
# --relax and the other round-based options run with --variants 1 instead of being ignored (M17, D122).
add_test(NAME round_options COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/round_options.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/round_options)
set_tests_properties(round_options PROPERTIES LABELS "route;integration" TIMEOUT 1800)  # 9 minutes under asan, over 10 under tsan
# The agent skills' scripts (D84): preflight findings on plane_smd, reports that board text cannot forge, sign-off
# verdicts and exit codes against a stand-in kicad-cli. Needs neither KiCad nor, for most of it, the engine.
add_test(NAME skills_scripts COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/skills_scripts.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/skills_scripts)
set_tests_properties(skills_scripts PROPERTIES LABELS "integration;skills" TIMEOUT 300)
# Buses (doc 05 §38, D91): generated boards routed lane by lane, judged by `tracemaker buses` on the written files
# (members routed, equal vias, skew within the limit from an option or a .kicad_dru rule), and a bus run at 1, 2 and
# 4 threads giving identical bytes. Needs no fixtures and no KiCad.
add_test(NAME bus_route COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/bus_route.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/bus_route)
set_tests_properties(bus_route PROPERTIES LABELS "route;integration" TIMEOUT 3600 PROCESSORS 4)  # 1.3 minutes in release; over 30 under asan
# Time-domain matching (doc 05 §59, D147): delay rules in ps on a generated DDR byte lane, judged by the DRC's KiCad 10.0.6 delay
# measurement (and by KiCad when kicad-cli is on the PATH). Needs no fixtures and no GPU.
add_test(NAME delay_tuning COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/delay_tuning.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/delay_tuning)
set_tests_properties(delay_tuning PROPERTIES LABELS "route;integration" TIMEOUT 1800 PROCESSORS 4)  # 15 s in release
add_test(NAME delay_room COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/delay_room.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/delay_room)
set_tests_properties(delay_room PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;integration" TIMEOUT 1800 PROCESSORS 8)  # 45 s in release
# After-route passes (doc 05 §39): style metric, power widening and stitching vias through the command line, on
# generated boards; KiCad's DRC judges the stitched board when kicad-cli is on the PATH.
add_test(NAME after_route_passes COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/after_route_passes.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/after_route_passes)
set_tests_properties(after_route_passes PROPERTIES LABELS "route;integration" TIMEOUT 900)
# Simple Route JSON (doc 08 §9): import a hand-made problem, route it, export the traces; every trace point on routed
# copper, every connection routed or reported; byte-identical conversion; KiCad's ratsnest when kicad-cli is there.
add_test(NAME srj_roundtrip COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/srj_roundtrip.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/srj_roundtrip)
set_tests_properties(srj_roundtrip PROPERTIES LABELS "route;integration" TIMEOUT 600)
# Native defaults and project overrides on generated boards; no downloaded fixtures.
add_test(NAME no_project_defaults COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/no_project_defaults.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/no_project_defaults)
set_tests_properties(no_project_defaults PROPERTIES SKIP_RETURN_CODE 77 LABELS "route;kicad;integration" TIMEOUT 600)
add_test(NAME fixture_preparation COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/fixture_preparation.py)
set_tests_properties(fixture_preparation PROPERTIES LABELS "integration" TIMEOUT 60)
add_test(NAME fixture_preparation_native COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/fixture_preparation_native.py)
set_tests_properties(fixture_preparation_native PROPERTIES SKIP_RETURN_CODE 77 LABELS "kicad;integration" TIMEOUT 600)

# Native DRC instance/multiplicity gates and conservative report-cap handling; no KiCad or fixtures needed.
add_test(NAME benchmark_drc_judge COMMAND python3 ${PROJECT_SOURCE_DIR}/bench/test_drc_judge.py)
set_tests_properties(benchmark_drc_judge PROPERTIES LABELS "python;benchmark" TIMEOUT 60)

# Advice (doc 17, issue #26): the command line end to end on a generated board, and the reference advisors against fake servers.
add_test(NAME advice_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/advice_cli.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/advice_cli)
set_tests_properties(advice_cli PROPERTIES LABELS "route;integration" TIMEOUT 600)
add_test(NAME advisor_scripts COMMAND python3 ${PROJECT_SOURCE_DIR}/advisors/test_advisors.py)
set_tests_properties(advisor_scripts PROPERTIES LABELS "python;integration" TIMEOUT 120)

# The viewer's stall latch and its drawing (issue #8), under Node without a browser; skipped where node is missing or too old to strip types (22.6+).
add_test(NAME viewer_stall COMMAND sh -c "node --experimental-strip-types -e 0 >/dev/null 2>&1 || exit 77; cd '${PROJECT_SOURCE_DIR}/viewer' && node --experimental-strip-types --no-warnings --test src/stall.test.ts src/stall_draw.test.ts src/returnpath_draw.test.ts src/footprintcheck_draw.test.ts src/burndown.test.ts")
set_tests_properties(viewer_stall PROPERTIES SKIP_RETURN_CODE 77 LABELS "viewer;integration" TIMEOUT 120)

# The reference-return audit (issue #7) through the command line; the board part needs the KiCad demo fixtures and skips without them.
add_test(NAME return_paths_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/return_paths.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/return_paths)
set_tests_properties(return_paths_cli PROPERTIES LABELS "route;integration" TIMEOUT 300)
add_test(NAME footprint_check_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/footprint_check.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/footprint_check)
set_tests_properties(footprint_check_cli PROPERTIES LABELS "route;integration" TIMEOUT 300)
add_test(NAME critical_nets_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/critical_nets.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/critical_nets)
set_tests_properties(critical_nets_cli PROPERTIES LABELS "route;integration" TIMEOUT 300)

# The board session an agent drives (doc 19, M18): both transports through the real binary, a hostile net name, replay, and equality with `route --variants 1`.
add_test(NAME session_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/session_cli.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/session_cli)
set_tests_properties(session_cli PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration;session" TIMEOUT 600)
# The session daemon (doc 19 §10): socket permissions, reuse by fingerprint, diff, undo, bad requests, shutdown.
add_test(NAME daemon_cli COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/daemon_cli.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/daemon_cli)
set_tests_properties(daemon_cli PROPERTIES SKIP_RETURN_CODE 77 LABELS "integration;session" TIMEOUT 600)
add_test(NAME live_status COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/integration/live_status.py $<TARGET_FILE:tracemaker> ${CMAKE_BINARY_DIR}/integration/live_status)
set_tests_properties(live_status PROPERTIES LABELS "integration" TIMEOUT 120)
