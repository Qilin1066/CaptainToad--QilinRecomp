# Engine hooks (docs/engine-map.md, docs/runtime-interfaces.md section 5b). toad_game: the per-version site tables,
# the pure arithmetic (pacing, cameras, display) and the overrides, which use the runtime core's loader functions
# (nx/runtime.h: module_at, find_symbol, log) and so link into the program. Its overrides use the core's nx/cpu.h
# (GNU extensions): built with the core (TOAD_CORE), not with MSVC's compiler.
if(NOT TOAD_CORE)
    return()
endif()
add_library(toad_game STATIC src/hooks.cpp src/native.cpp src/sites_v130.cpp src/overrides.cpp src/start_stage.cpp src/szs.cpp)
target_include_directories(toad_game PUBLIC include ${PROJECT_SOURCE_DIR}/runtime/include)
target_link_libraries(toad_game PUBLIC toad_pacing PRIVATE qilin_warnings)

# The tables, the arithmetic and the overrides against a made-up main module (the test has its own loader).
add_executable(toad_game_test tests/game_test.cpp)
target_link_libraries(toad_game_test PRIVATE toad_game qilin_warnings)
target_compile_definitions(toad_game_test PRIVATE TOAD_GAME_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")
add_test(NAME toad_game_test COMMAND toad_game_test)

# The 1.3.0 table against the lifter's symbol table of the player's main (generated/<version>/main/table.cpp):
# TOAD_MAIN_TABLE names it. Skips (77) without it, as on CI.
add_executable(toad_game_symbols_test tests/symbols_test.cpp)
target_link_libraries(toad_game_symbols_test PRIVATE toad_game qilin_warnings)
add_test(NAME toad_game_symbols_test COMMAND toad_game_symbols_test)
set_tests_properties(toad_game_symbols_test PROPERTIES SKIP_RETURN_CODE 77)
