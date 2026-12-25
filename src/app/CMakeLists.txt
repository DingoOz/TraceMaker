find_package(CLI11 CONFIG REQUIRED)
find_package(nlohmann_json 3 REQUIRED)
# One `route` run as a library function: shared by the CLI and the Python bindings (bindings/); and the open-connection causes (doc 05 §55).
add_library(tm_app_route STATIC route_job.cpp causes.cpp chains.cpp)
add_library(tm::app_route ALIAS tm_app_route)
target_link_libraries(tm_app_route PUBLIC tm::route tm::analysis nlohmann_json::nlohmann_json PRIVATE tm::advice tm::report tm::passes tm::crules tm::core tm::gpu tm::io tm::learn tm::server tm::replay tm::viz)
tm_set_warnings(tm_app_route)

# The options screen (`tracemaker tui`): the model is free of terminal and CLI code, so the unit tests link it.
add_library(tm_app_tui STATIC tui.cpp tui_term.cpp tui_jobs.cpp)
add_library(tm::app_tui ALIAS tm_app_tui)
target_include_directories(tm_app_tui PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(tm_app_tui PUBLIC nlohmann_json::nlohmann_json)
tm_set_warnings(tm_app_tui)

add_executable(tracemaker main.cpp inspect.cpp defects.cpp build_cmd.cpp)
target_link_libraries(tracemaker PRIVATE tm::analysis tm::advice tm::app_route tm::app_tui tm::report tm::passes tm::crules tm::core tm::gpu tm::io tm::drc tm::route tm::learn tm::server tm::session tm::viz CLI11::CLI11 nlohmann_json::nlohmann_json)
tm_set_warnings(tracemaker)
