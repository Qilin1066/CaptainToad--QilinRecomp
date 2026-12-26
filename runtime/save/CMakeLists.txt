# The player's save from a Switch emulator (import.hpp): found, checked and brought into the data folder, at the
# first start or from the settings menu; and the save data's commit (commit.hpp), which nn::fs::CommitSaveData
# (runtime/src/hle_fs.cpp) runs. Pure filesystem code (toad_save); the first start's message box when the program
# has SDL3 (toad_save_ask).
add_library(toad_save STATIC src/import.cpp src/commit.cpp src/players.cpp)
target_include_directories(toad_save PUBLIC include)
target_link_libraries(toad_save PRIVATE qilin_rt qilin_warnings)

if(TARGET SDL3::SDL3-static)
    add_library(toad_save_ask STATIC src/ask_sdl.cpp)
    target_link_libraries(toad_save_ask PUBLIC toad_save PRIVATE qilin_paths SDL3::SDL3-static qilin_warnings)
endif()

# Saves found in made-up emulator folders (every emulator, each system's layout, Ryujinx's save index), the save
# file check, the import with its backup, the staged import and the first start's question.
add_executable(toad_save_test tests/save_test.cpp)
target_link_libraries(toad_save_test PRIVATE toad_save qilin_rt qilin_warnings)
add_test(NAME toad_save_test COMMAND toad_save_test)

# The commit: working copy and committed save, and crashes at every step of a commit (stopped there, then the next
# start's recovery).
add_executable(toad_commit_test tests/commit_test.cpp)
target_link_libraries(toad_commit_test PRIVATE toad_save qilin_rt qilin_warnings)
add_test(NAME toad_commit_test COMMAND toad_commit_test)

# Add-on content: nn::aoc and nn::fs::MountAddOnContent (runtime/src/hle_system.cpp, hle_fs.cpp) on made-up
# layouts, called as the game calls them (docs/dlc.md). Needs the core's GNU extensions (nx/cpu.h): not MSVC.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    add_executable(toad_aoc_test tests/aoc_test.cpp tests/aoc_stub.cpp
        ${PROJECT_SOURCE_DIR}/runtime/src/hle_fs.cpp ${PROJECT_SOURCE_DIR}/runtime/src/hle_system.cpp ${PROJECT_SOURCE_DIR}/runtime/src/read_ahead.cpp
        ${PROJECT_SOURCE_DIR}/runtime/src/platform.cpp)
    target_include_directories(toad_aoc_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime/src ${PROJECT_SOURCE_DIR}/runtime/include)
    target_link_libraries(toad_aoc_test PRIVATE toad_save qilin_paths qilin_rt qilin_warnings)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT APPLE)
        target_compile_options(toad_aoc_test PRIVATE -mcx16)
    endif()
    find_package(Threads REQUIRED)
    target_link_libraries(toad_aoc_test PRIVATE Threads::Threads)
    add_test(NAME toad_aoc_test COMMAND toad_aoc_test)
    add_test(NAME toad_aoc_deep_test COMMAND toad_aoc_test --deep)
    add_test(NAME toad_aoc_mods_late_test COMMAND toad_aoc_test --mods late)
    add_test(NAME toad_aoc_mods_damaged_test COMMAND toad_aoc_test --mods damaged)
endif()
