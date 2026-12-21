# Replays and frame capture (docs/testing.md): input scripts played as nn::hid's PadSource, the guest's clocks
# fixed, the pictures shown hashed and written as PNG. No nx::CPU: the core calls it (nx/replay/replay.hpp).
add_library(toad_replay STATIC src/script.cpp src/player.cpp src/capture.cpp src/replay.cpp)
target_include_directories(toad_replay PUBLIC include ${PROJECT_SOURCE_DIR}/runtime/hid/include
                           ${PROJECT_SOURCE_DIR}/host/include ${PROJECT_SOURCE_DIR}/runtime/include)
target_link_libraries(toad_replay PRIVATE qilin_rt qilin_warnings)
# The PNG writer (qilin::host::png_rgb) is the host layer's; without it, the library carries its own copy.
set(TOAD_REPLAY_PNG ${PROJECT_SOURCE_DIR}/host/src/capture.cpp)
if(NOT TARGET qilin_host)
    target_sources(toad_replay PRIVATE ${TOAD_REPLAY_PNG})
endif()

# Scripts (with the corpus tools/tests/replay_check_test.py reads too), the controllers they make as nn::hid maps
# them, the clocks, the hash and the PNG, and the program's side (lockstep, the end) on synthetic pictures.
# (Needs toad_hid, built with the core: not with MSVC's compiler.)
if(TARGET toad_hid)
    add_executable(toad_replay_test tests/replay_test.cpp ${PROJECT_SOURCE_DIR}/runtime/hid/tests/runtime_stub.cpp)
    if(TARGET qilin_host)
        target_sources(toad_replay_test PRIVATE ${TOAD_REPLAY_PNG})
    endif()
    target_include_directories(toad_replay_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime/hid/tests)
    target_link_libraries(toad_replay_test PRIVATE toad_replay toad_hid qilin_warnings)
    target_compile_definitions(toad_replay_test PRIVATE TOAD_REPLAY_CORPUS="${CMAKE_CURRENT_SOURCE_DIR}/tests/script_corpus.txt")
    add_test(NAME toad_replay_test COMMAND toad_replay_test)
endif()

# tools/check/replay_check.py on a fake game: the scenes, the script check against the same corpus, comparisons.
if(Python3_FOUND)
    add_test(NAME toad_replay_check_test COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/tests/replay_check_test.py)
endif()
