find_package(nlohmann_json 3 REQUIRED)
# After-route passes (doc 05 §39): power track widening, the style metric, stitching vias; repair windows (§75).
add_library(tm_passes STATIC style.cpp widen.cpp stitch.cpp pour.cpp repair.cpp octilinear.cpp pin_swap.cpp gloss.cpp multichannel.cpp power_integrity.cpp layout_fixes.cpp silk.cpp thermal_lanes.cpp)
add_library(tm::passes ALIAS tm_passes)
target_link_libraries(tm_passes PUBLIC tm::route tm::drc tm::model tm::geom nlohmann_json::nlohmann_json PRIVATE tm::crules tm::io)
tm_set_warnings(tm_passes)
