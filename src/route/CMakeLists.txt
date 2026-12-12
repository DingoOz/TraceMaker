add_library(tm_route STATIC obstacles.cpp ref_map.cpp router.cpp global_router.cpp escape.cpp escape_flow.cpp bundle.cpp fanout_heads.cpp centerline_stub.cpp heat_grid.cpp diff_pair.cpp bus.cpp xsignal.cpp route_guide.cpp layer_limits.cpp legalize.cpp cut_test.cpp)
add_library(tm::route ALIAS tm_route)
target_link_libraries(tm_route PUBLIC tm::drc tm::model tm::geom tm::core PRIVATE tm::gpu)
tm_set_warnings(tm_route)
