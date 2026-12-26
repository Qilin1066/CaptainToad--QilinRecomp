# The player kit's CMake side for Captain Toad: Treasure Tracker. Included
# from CMakeLists.txt after the host layer (SDL3, Dear ImGui and volk known):
#
#   include(tools/player-kit/toad-kit.cmake)
#
# It makes:
#   qilin                the kit's tool (tools/player-kit/qilin): identify,
#                        extract and lift, what kit/game.txt's steps run
#   qilin_tests          its test (ctest qilin_tests): AES against the
#                        standards' vectors; PFS0, NCA, BKTR, RomFS, CNMT,
#                        identify and extract on containers made in the test
#   the launcher         tools/player-kit/launcher (the family's, unchanged):
#                        qilin_launcher_core and its tests, and with the host
#                        layer the program qilin_launcher ("Play <Title>")
#   qilin_game_icon      Windows: the game's icon, linked on the player's PC
# and, with -DQILIN_PLAYER_KIT=ON, once the runtime calls it:
#   toad_player_kit(LIBRARIES <the runtime's targets, SDL3-static, ...>)
#                        the download's archive (captaintoad_kit), its link
#                        check and install component (player-kit.cmake)

option(QILIN_PLAYER_KIT "Build the player kit (tools/player-kit): the game's runtime as one archive, for the downloads" OFF)
option(QILIN_REQUIRE_LAUNCHER_TESTS "Require the launcher's build test (CI): a native build, not a cross-compile" OFF)
if(QILIN_REQUIRE_LAUNCHER_TESTS AND CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "the launcher's build test needs a native build")
endif()

# ---- qilin: the player's NSP files, their keys, the lifter ----
set(TOAD_QILIN_DIR ${CMAKE_CURRENT_LIST_DIR}/qilin)
add_library(toad_switch_fs STATIC ${TOAD_QILIN_DIR}/aes.cpp ${TOAD_QILIN_DIR}/switch_keys.cpp ${TOAD_QILIN_DIR}/switch_fs.cpp
                                  ${TOAD_QILIN_DIR}/game.cpp ${TOAD_QILIN_DIR}/run.cpp ${TOAD_QILIN_DIR}/../../../runtime/gpu/src/sha256.cpp)
target_include_directories(toad_switch_fs PUBLIC ${TOAD_QILIN_DIR} PRIVATE ${TOAD_QILIN_DIR}/../../../runtime/gpu/src)
target_link_libraries(toad_switch_fs PUBLIC qilin_paths PRIVATE qilin_rt qilin_warnings)
if(NOT QILIN_IOS)
    find_package(Threads REQUIRED)
    add_executable(qilin ${TOAD_QILIN_DIR}/main.cpp)
    target_link_libraries(qilin PRIVATE toad_switch_fs qilin_warnings Threads::Threads)
    target_compile_definitions(qilin PRIVATE TOAD_VERSION="${PROJECT_VERSION}")
    add_executable(qilin_tests ${TOAD_QILIN_DIR}/qilin_test.cpp)
    target_include_directories(qilin_tests PRIVATE ${TOAD_QILIN_DIR}/../../../runtime/gpu/src)
    target_link_libraries(qilin_tests PRIVATE toad_switch_fs qilin_warnings)
    add_test(NAME qilin_tests COMMAND qilin_tests)

    # ---- The launcher (the family's: ADOPTING.md there) ----
    set(QILIN_LAUNCHER_QILIN qilin)
    include(${CMAKE_CURRENT_LIST_DIR}/launcher/launcher.cmake)
endif()

if(QILIN_HOST AND NOT QILIN_IOS)
    qilin_launcher_program(IMGUI_DIR ${imgui_SOURCE_DIR} LIBRARIES qilin_imgui qilin_volk SDL3::SDL3-static Threads::Threads)
    if(WIN32)
        # The launcher's icon for the game too, which the player's PC links
        # (the player kit's icon.o; QILIN_WINDOWS_RESOURCES is launcher.cmake's).
        if(QILIN_WINDOWS_RESOURCES)
            add_library(qilin_game_icon OBJECT ${CMAKE_CURRENT_LIST_DIR}/game_icon.rc)
        elseif(QILIN_PLAYER_KIT)
            message(FATAL_ERROR "the player kit needs QILIN_WINDOWS_RESOURCES=ON (the game's icon)")
        endif()
    endif()
endif()

# ---- The downloads ----
if(QILIN_PLAYER_KIT AND NOT QILIN_HOST)
    message(FATAL_ERROR "the player kit needs the host layer (QILIN_HOST)")
endif()
if(QILIN_PLAYER_KIT AND QILIN_SANITIZE)
    message(FATAL_ERROR "the player kit is a release build: configure it without QILIN_SANITIZE")
endif()
include(${CMAKE_CURRENT_LIST_DIR}/player-kit.cmake)

# The game's download: everything but the lifted code. The lifted code is
# compiled on the player's computer with the same floating-point contract as
# here (no contraction: the guest's fused operations are std::fma), and its
# calls nest as deeply as the guest's (a 16 MB main stack on Windows).
function(toad_player_kit)
    cmake_parse_arguments(PARSE_ARGV 0 toad "" "" "LIBRARIES")
    if(NOT QILIN_PLAYER_KIT)
        return()
    endif()
    # A guest loop that only waits is no loop the compiler may drop, and guest memory has no types.
    set(lifted_flags -ffp-contract=off -fno-strict-aliasing -fno-finite-loops)
    if(NOT APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
        # zig keeps a frame pointer in every function unless told otherwise: a register, and three instructions in each
        # of 77,000 functions. (Apple's ABI wants one.)
        list(APPEND lifted_flags -fomit-frame-pointer)
    endif()
    qilin_player_kit(captaintoad LIBRARIES ${toad_LIBRARIES} CXXFLAGS ${lifted_flags} STACK 16777216 FIXED_BASE)
endfunction()
