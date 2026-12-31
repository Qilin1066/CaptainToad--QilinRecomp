cmake_minimum_required(VERSION 3.25)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/pinned_sources.cmake")
# macOS: what players run (the runtime) is built for macOS 10.15, the oldest
# macOS a Vulkan 1.3 MoltenVK runs on; so runtime code avoids std::format,
# which Apple's libc++ only has from 13.3. The developer tools (qilin, the
# tests) need 13.3 and are built for it.
# iPadOS and iOS (-DCMAKE_SYSTEM_NAME=iOS, tools/player-kit/ios.cmake): iOS
# 16, the oldest the iOS kit is built for (docs/platforms.md, the iPad).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS" AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 16.0 CACHE STRING "oldest iOS the runtime runs on")
endif()
if(APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 10.15 CACHE STRING "oldest macOS the runtime runs on")
endif()
# The single source of the version number (see CHANGELOG.md for the scheme).
project(CaptainToadQilinRecomp VERSION 0.6.1 LANGUAGES C CXX)


# ---- Language: C++23 everywhere (recompiler, runtime, generated code) ----
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# No C++ modules anywhere: without this, Ninja builds scan every C++ source
# for them with clang-scan-deps, which zig's Clang (the Linux download's
# compiler, and a Windows PC's without LLVM) doesn't have.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Minimum compilers for the C++23 language and library features we use:
# GCC 14, Clang 19, Xcode 16 (AppleClang 16), Visual Studio 2022 17.10
# (std::expected, std::print, std::ranges, std::string::contains).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} is too old: C++23 <print> needs GCC 14 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19)
    # Clang 18 lacks the C++20 concepts level libstdc++ requires for std::expected.
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Clang 19 or newer")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 16)
    message(FATAL_ERROR "AppleClang ${CMAKE_CXX_COMPILER_VERSION} is too old: needs Xcode 16 or newer")
elseif(MSVC AND MSVC_VERSION LESS 1940)
    message(FATAL_ERROR "MSVC ${MSVC_VERSION} is too old: needs Visual Studio 2022 17.10 or newer")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "64-bit hosts only (see README.md)")
endif()

option(QILIN_WERROR "Treat warnings in our own code as errors" OFF)
# iPadOS and iOS: the game's runtime only (the iOS kit), for a device or the
# Simulator. QILIN_IOS is defined for every compile: the
# host layer's iOS side (host/src/ios.cpp), the game's data folder in the
# app's Documents (host/src/paths.cpp).
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(QILIN_IOS ON)
    add_compile_definitions(QILIN_IOS=1)
else()
    set(QILIN_IOS OFF)
endif()
# QILIN_ANDROID, too, for every compile: the host layer's Android side (host/src/display.cpp: the whole screen, the
# phone's turning, its motor and motion sensors).
if(ANDROID)
    add_compile_definitions(QILIN_ANDROID=1)
endif()

# Floating point is bit-exact with the guest: the host compiler must not fuse
# a multiply and an add on its own (AArch64's FMADD family is fused, and is
# written as fused, nx/cpu.h's fma; nothing else is).
if(NOT MSVC)
    add_compile_options(-ffp-contract=off)
endif()

# Sanitizers: -DQILIN_SANITIZE=address,undefined (GCC, Clang; MSVC has "address" alone) builds everything with
# them, and the first report stops the program. The code lifted from the game is left out unless
# QILIN_SANITIZE_LIFTED is on (32 large files: several times the build time); the lifter's output
# is covered either way by the differential test, whose lifted code always gets them.
set(QILIN_SANITIZE "" CACHE STRING "Sanitizers to build with, e.g. address,undefined (MSVC: address)")
option(QILIN_SANITIZE_LIFTED "With QILIN_SANITIZE: the game's lifted code too" OFF)
if(QILIN_SANITIZE)
    if(MSVC)
        if(NOT QILIN_SANITIZE STREQUAL "address")
            message(FATAL_ERROR "QILIN_SANITIZE: MSVC has only \"address\"")
        endif()
        # (/RTC1, a debug build's default, and incremental links don't go with it.)
        string(REGEX REPLACE "/RTC(su|[1su])" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
        string(REGEX REPLACE "/RTC(su|[1su])" "" CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG}")
        add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/fsanitize=address>)
        add_link_options(/INCREMENTAL:NO /DEBUG)
    else()
        add_compile_options(-fsanitize=${QILIN_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${QILIN_SANITIZE})
    endif()
endif()

# For this machine's own CPU (a build that runs only here): the Raspberry
# Pi 4's Cortex-A72, say,
# instead of the baseline ARMv8.0 or x86-64. Off by default (CI, downloads).
option(QILIN_NATIVE "Optimise for the CPU of the machine building (not portable)" OFF)
if(QILIN_NATIVE AND NOT MSVC)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        add_compile_options(-mcpu=native)
    else()
        add_compile_options(-march=native)
    endif()
elseif(QILIN_NATIVE AND MSVC)
    # MSVC has no "native": /arch:AVX2 (with FMA, for the Wii's fused
    # multiply-adds) when this machine runs it.
    try_run(qilin_avx2_runs qilin_avx2_compiles ${CMAKE_BINARY_DIR}/cpu_avx2 ${CMAKE_SOURCE_DIR}/cmake/cpu_avx2.cpp)
    if(qilin_avx2_compiles AND qilin_avx2_runs EQUAL 0)
        add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:/arch:AVX2>)
        message(STATUS "QILIN_NATIVE: /arch:AVX2")
    else()
        message(STATUS "QILIN_NATIVE: this CPU has no AVX2 and FMA; the baseline instructions")
    endif()
endif()

# ---- Warnings for our own targets ----
add_library(qilin_warnings INTERFACE)
if(MSVC)
    target_compile_options(qilin_warnings INTERFACE "$<$<COMPILE_LANGUAGE:C,CXX>:/W4;/permissive-;/utf-8;/Zc:__cplusplus;/Zc:preprocessor>")
    # fopen/strerror etc. are standard C++; MSVC's "use the _s variants" advice is not.
    target_compile_definitions(qilin_warnings INTERFACE _CRT_SECURE_NO_WARNINGS)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE -Werror)
    endif()
endif()

# Developer tools on macOS: macOS 13.3 or later (std::format).
function(qilin_tool target)
    if(APPLE)
        target_compile_options(${target} PRIVATE -mmacosx-version-min=13.3)
        target_link_options(${target} PRIVATE -mmacosx-version-min=13.3)
    endif()
endfunction()

# ---- UTF-8 paths and command lines (runtime/include/qilin/path.hpp, command_line.hpp) ----
add_library(qilin_paths INTERFACE)
target_include_directories(qilin_paths INTERFACE runtime/include)
if(WIN32)
    target_link_libraries(qilin_paths INTERFACE shell32)  # CommandLineToArgvW: the UTF-16 command line
endif()

# ---- The family's shared runtime pieces: files, crash reports (report.cpp) ----
# With the host layer's parts that need neither SDL nor Vulkan and that a build without a window uses too: what a crash
# says, a moment's wait where memory is short, the files being written when it does, the system asking the program to end, the computer having slept.
add_library(qilin_rt STATIC runtime/src/report.cpp runtime/src/file.cpp runtime/src/fine_condition.cpp runtime/src/game_priority.cpp runtime/src/page_watch.cpp runtime/src/long_frame.cpp
            host/src/crash_report.cpp host/src/short_memory.cpp host/src/quit_request.cpp host/src/computer_sleep.cpp host/src/screen_dark.cpp host/src/heat.cpp
            host/src/writes_under_way.cpp host/src/start_again.cpp)
target_include_directories(qilin_rt PUBLIC runtime/include host/include)
find_package(Threads REQUIRED)
target_link_libraries(qilin_rt PUBLIC qilin_paths PRIVATE Threads::Threads ${CMAKE_DL_LIBS} qilin_warnings)

enable_testing()
find_package(Python3 COMPONENTS Interpreter)

option(QILIN_HOST "Build the host platform layer (window, Vulkan, input, audio)" ON)
if(QILIN_HOST)
    include(FetchContent)
    set(FETCHCONTENT_QUIET ON)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)  # synthetic input: not needed
    if(QILIN_IOS)
        # Not used on iPadOS: OpenGL ES (no OpenGL anywhere), the camera, and
        # HIDAPI, whose Bluetooth controllers would need a Bluetooth
        # permission; controllers come through Apple's GameController.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
        set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
        set(SDL_HIDAPI OFF CACHE BOOL "" FORCE)
    elseif(ANDROID)
        # The game draws with Vulkan. SDL's OpenGL ES renderer would need
        # libGLESv2 and libEGL in the link the phone makes of the game
        # (DeviceBuild.java), which the APK's kit doesn't carry.
        set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(SDL3 GIT_REPOSITORY https://github.com/libsdl-org/SDL GIT_TAG release-3.4.20 GIT_SHALLOW ON)
    FetchContent_Declare(VulkanHeaders GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers
                         GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON)
    # volk is one C file: fetched without its own CMake project (SOURCE_SUBDIR points nowhere).
    FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk GIT_TAG vulkan-sdk-1.4.363.0 GIT_SHALLOW ON
                         SOURCE_SUBDIR no-cmake)
    FetchContent_MakeAvailable(SDL3 VulkanHeaders volk)
    include(cmake/wii-remote.cmake)
    target_include_directories(SDL3-static PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/host/include")
    # SDL's precompiled header off: zig's compiler (the Linux download's) can't write one (-Xclang -emit-pch ends
    # in a link of the header: "unknown file type"), and the other compilers lose a few seconds without it.
    set_target_properties(SDL3-static PROPERTIES DISABLE_PRECOMPILE_HEADERS ON)
    # SDL's Wayland protocol headers, made from its own XML, before the
    # system's: SDL adds them as a system folder, and
    # zig's compiler (the Linux download's) searches the system's
    # /usr/include first, whose older wayland-client-protocol.h (Ubuntu
    # 22.04's) lacks what SDL uses (WL_KEYBOARD_KEY_STATE_REPEATED). SDL
    # includes them in quotes, and -iquote folders come before every -I and
    # -isystem one. (An option, not an include folder: CMake would merge
    # that into SDL's system one.)
    if(TARGET SDL3-static AND EXISTS "${sdl3_BINARY_DIR}/wayland-generated-protocols" AND NOT MSVC)
        target_compile_options(SDL3-static BEFORE PRIVATE "-iquote${sdl3_BINARY_DIR}/wayland-generated-protocols")
    endif()
    add_library(qilin_volk STATIC ${volk_SOURCE_DIR}/volk.c)
    target_include_directories(qilin_volk PUBLIC ${volk_SOURCE_DIR})
    target_link_libraries(qilin_volk PUBLIC Vulkan::Headers ${CMAKE_DL_LIBS})
    target_compile_definitions(qilin_volk PUBLIC VK_NO_PROTOTYPES)
    if(QILIN_IOS)
        # MoltenVK is linked in statically (iOS has no dlopen for it), and
        # its library defines every Vulkan function under its own name: volk's
        # pointers of the same names go into namespace volk (VOLK_NAMESPACE,
        # which compiles volk.c as C++), and volk is given MoltenVK's
        # vkGetInstanceProcAddr (host/src/moltenvk.cpp). The window's
        # surface is a Metal layer's (VK_EXT_metal_surface).
        set_source_files_properties(${volk_SOURCE_DIR}/volk.c PROPERTIES LANGUAGE CXX)
        target_compile_definitions(qilin_volk PUBLIC VOLK_NAMESPACE VK_USE_PLATFORM_METAL_EXT)
    endif()

    # Dear ImGui (MIT) for the settings menu: the commit (v1.93.0), its core and its SDL3 and Vulkan
    # backends, fetched and pinned. Its Vulkan backend loads its functions
    # through volk (no prototypes).
    qilin_declare_archive(imgui https://github.com/ocornut/imgui/archive/c1aaac65e896a45f81f47a4d68f9959e0f86c859.tar.gz
        b3d8f99838bb3ff05e14185562345f85e00c032da4d8fc277608d7898d847114)
    FetchContent_MakeAvailable(imgui)
    add_library(qilin_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp ${imgui_SOURCE_DIR}/imgui_draw.cpp ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
    target_include_directories(qilin_imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
    target_compile_definitions(qilin_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES VK_NO_PROTOTYPES IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
    target_link_libraries(qilin_imgui PUBLIC SDL3::SDL3-static Vulkan::Headers)
    if(MSVC)
        target_compile_options(qilin_imgui PRIVATE /W0)  # third-party code: its warnings aren't ours
    else()
        target_compile_options(qilin_imgui PRIVATE -w)
    endif()

    # SMAA's tables and AMD FSR 1's constants (both MIT), pinned in host/shaders/post/third_party.txt
    # (fetched, never committed).
    set(QILIN_POST_SOURCES ${CMAKE_BINARY_DIR}/_deps/qilin_post)
    qilin_fetch_pinned_sources("${CMAKE_CURRENT_SOURCE_DIR}/host/shaders/post/third_party.txt" "${QILIN_POST_SOURCES}")
    add_library(qilin_host STATIC host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/fsr_constants.cpp
                host/src/audio.cpp host/src/paths.cpp host/src/power_saving.cpp host/src/image.cpp host/src/png_read.cpp host/src/capture.cpp host/src/cache_file.cpp
                host/src/start_mark.cpp host/src/fsr3/fsr3_upscale.cpp host/src/fsr3/fsr3_fg.cpp)
    target_include_directories(qilin_host PUBLIC host/include PRIVATE runtime/include ${QILIN_POST_SOURCES})  # (qilin/path.hpp)
    target_link_libraries(qilin_host PUBLIC qilin_volk PRIVATE SDL3::SDL3-static qilin_rt qilin_warnings)
    if(QILIN_IOS)
        target_sources(qilin_host PRIVATE host/src/ios.cpp host/src/moltenvk.cpp)
    endif()
    # Vulkan structures are written {sType} with the rest zeroed: that's the idiom, not a mistake.
    # (On the sources, so it comes after -Wextra on the command line.)
    if(NOT MSVC)
        set_source_files_properties(host/src/vulkan.cpp host/src/display.cpp host/src/post.cpp host/src/audio.cpp host/src/paths.cpp
                                    host/src/ios.cpp host/tests/vktest.cpp host/src/fsr3/fsr3_upscale.cpp host/src/fsr3/fsr3_fg.cpp
                                    PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
    # AMD's own header, built for the CPU: its warnings aren't ours.
    set_source_files_properties(host/src/fsr_constants.cpp PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>")

    # The Vulkan layer's own test: a device, an offscreen frame, read back. Skips
    # (exit 77) where there's no Vulkan 1.3 device, as on CI runners.
    add_executable(qilin_vktest host/tests/vktest.cpp)
    target_link_libraries(qilin_vktest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_vktest COMMAND qilin_vktest)
    set_tests_properties(qilin_vktest PROPERTIES SKIP_RETURN_CODE 77)

    # The data folder from TOAD_SAVE_DIR named in Japanese and with accents:
    # created where it says, and a file written and read back there.
    add_executable(qilin_paths_test host/tests/paths_test.cpp)
    target_link_libraries(qilin_paths_test PRIVATE qilin_host qilin_rt qilin_warnings)
    add_test(NAME qilin_paths_test COMMAND qilin_paths_test)
    # QILIN_SAVE_DIR, as the player kit's launcher passes the data folder (the game's own variable unset).
    add_test(NAME qilin_paths_launcher_test COMMAND qilin_paths_test launcher)
    add_test(NAME qilin_paths_relative_test COMMAND qilin_paths_test relative)
    add_test(NAME qilin_paths_override_test COMMAND qilin_paths_test override)
    # The family's shared folder of an earlier release (the Wii games' v0.17.0) moved to the new place, or
    # played from while the move fails (host/src/paths.cpp's move_old_folder, on folders of the test's own).
    add_test(NAME qilin_paths_move_test COMMAND qilin_paths_test move)

    # One copy of the game to a data folder (paths.hpp's lock).
    add_executable(qilin_folder_lock_test host/tests/folder_lock_test.cpp)
    target_link_libraries(qilin_folder_lock_test PRIVATE qilin_host qilin_warnings)
    add_test(NAME qilin_folder_lock_test COMMAND qilin_folder_lock_test)

    # A controller reaches the game (SDL's virtual gamepad). Needs a window:
    # skips where there's no display, as on CI runners.
    add_executable(qilin_padtest host/tests/padtest.cpp)
    target_link_libraries(qilin_padtest PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    add_test(NAME qilin_padtest COMMAND qilin_padtest)
    add_test(NAME qilin_controller_inventory_test COMMAND qilin_padtest --inventory)
    set_tests_properties(qilin_padtest PROPERTIES SKIP_RETURN_CODE 77)
    # The sound output's callback and queue on SDL's dummy driver.
    add_executable(qilin_audio_callback_test host/tests/audio_callback_test.cpp)
    target_link_libraries(qilin_audio_callback_test PRIVATE qilin_host SDL3::SDL3-static qilin_warnings)
    qilin_tool(qilin_audio_callback_test)
    add_test(NAME qilin_audio_callback_test COMMAND qilin_audio_callback_test)
    set_tests_properties(qilin_audio_callback_test PROPERTIES ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_AUDIO_DEVICE_SAMPLE_FRAMES=128" TIMEOUT 90)

    add_executable(qilin_image_test host/tests/image_test.cpp)
    target_link_libraries(qilin_image_test PRIVATE qilin_host qilin_warnings)
    add_test(NAME qilin_image_test COMMAND qilin_image_test)
endif()

# ---- The player kit (tools/player-kit): the NSP extractor, the launcher, the downloads ----
include(tools/player-kit/toad-kit.cmake)

# ---- Tests that need neither the game nor a host layer ----
# A capture's files, the PNG and tar writers (capture.cpp), read back by an independent reading of
add_executable(qilin_capture_test host/tests/capture_test.cpp host/src/capture.cpp)
target_include_directories(qilin_capture_test PRIVATE host/include)
target_link_libraries(qilin_capture_test PRIVATE qilin_paths qilin_warnings)
add_test(NAME qilin_capture_test COMMAND qilin_capture_test)
add_executable(qilin_frame_times_test host/tests/frame_times_test.cpp)
target_include_directories(qilin_frame_times_test PRIVATE host/include)
target_link_libraries(qilin_frame_times_test PRIVATE qilin_warnings)
add_test(NAME qilin_frame_times_test COMMAND qilin_frame_times_test)
add_executable(qilin_audio_transition_test host/tests/audio_transition_test.cpp)
target_include_directories(qilin_audio_transition_test PRIVATE host/include)
target_link_libraries(qilin_audio_transition_test PRIVATE qilin_warnings)
add_test(NAME qilin_audio_transition_test COMMAND qilin_audio_transition_test)
add_executable(qilin_cache_file_test host/tests/cache_file_test.cpp host/src/cache_file.cpp)
target_include_directories(qilin_cache_file_test PRIVATE host/include)
target_link_libraries(qilin_cache_file_test PRIVATE qilin_paths qilin_rt qilin_warnings)
add_test(NAME qilin_cache_file_test COMMAND qilin_cache_file_test)
# The menu's Back + Start: neither button reaches the game on the way to the menu.
add_executable(qilin_menu_shortcut_test host/tests/menu_shortcut_test.cpp)
target_include_directories(qilin_menu_shortcut_test PRIVATE host/include)
target_link_libraries(qilin_menu_shortcut_test PRIVATE qilin_warnings)
add_test(NAME qilin_menu_shortcut_test COMMAND qilin_menu_shortcut_test)
add_executable(qilin_touch_controls_test host/tests/touch_controls_test.cpp)
target_include_directories(qilin_touch_controls_test PRIVATE host/include)
target_link_libraries(qilin_touch_controls_test PRIVATE qilin_warnings)
add_test(NAME qilin_touch_controls_test COMMAND qilin_touch_controls_test)
add_executable(qilin_start_again_test host/tests/start_again_test.cpp)
target_link_libraries(qilin_start_again_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME qilin_start_again_test COMMAND qilin_start_again_test one "two words" "" last)
# The timed waits of the main loop, the sound and the guest's threads: they sleep.
add_executable(qilin_fine_condition_test runtime/tests/fine_condition_test.cpp)
target_link_libraries(qilin_fine_condition_test PRIVATE qilin_rt Threads::Threads qilin_warnings)
add_test(NAME qilin_fine_condition_test COMMAND qilin_fine_condition_test)
# The game's threads ahead of other programs, and back.
add_executable(qilin_game_priority_test runtime/tests/game_priority_test.cpp)
target_link_libraries(qilin_game_priority_test PRIVATE qilin_rt Threads::Threads qilin_warnings)
add_test(NAME qilin_game_priority_test COMMAND qilin_game_priority_test)
# What the log says of a picture that came late.
add_executable(qilin_long_frame_test runtime/tests/long_frame_test.cpp)
target_link_libraries(qilin_long_frame_test PRIVATE qilin_rt Threads::Threads qilin_warnings)
add_test(NAME qilin_long_frame_test COMMAND qilin_long_frame_test)
# Writes to watched memory, seen by the processor (the renderer's kept buffers).
add_executable(qilin_page_watch_test runtime/tests/page_watch_test.cpp)
target_link_libraries(qilin_page_watch_test PRIVATE qilin_rt Threads::Threads qilin_warnings)
add_test(NAME qilin_page_watch_test COMMAND qilin_page_watch_test)
set_tests_properties(qilin_page_watch_test PROPERTIES SKIP_RETURN_CODE 77)
# What a crash says: the fault and its callers (Windows), a signal's name (elsewhere).
add_executable(qilin_crash_report_test host/tests/crash_report_test.cpp host/src/crash_report.cpp)
target_include_directories(qilin_crash_report_test PRIVATE host/include)
target_link_libraries(qilin_crash_report_test PRIVATE Threads::Threads qilin_warnings ${CMAKE_DL_LIBS})
add_test(NAME qilin_crash_report_test COMMAND qilin_crash_report_test)

# Small pieces that decide something without a window: a sleep noticed, a window shown too long, pads the system hides.
if(TARGET SDL3::Headers)
    add_executable(qilin_phone_parts_test host/tests/phone_parts_test.cpp)
    target_include_directories(qilin_phone_parts_test PRIVATE host/include $<TARGET_PROPERTY:SDL3::Headers,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(qilin_phone_parts_test PRIVATE qilin_warnings)
    add_test(NAME qilin_phone_parts_test COMMAND qilin_phone_parts_test)
endif()

add_executable(qilin_watches_test host/tests/watches_test.cpp)
target_include_directories(qilin_watches_test PRIVATE host/include)
target_link_libraries(qilin_watches_test PRIVATE qilin_rt qilin_warnings)
add_test(NAME qilin_watches_test COMMAND qilin_watches_test)
add_executable(qilin_analog_test host/tests/analog_test.cpp)
target_include_directories(qilin_analog_test PRIVATE host/include)
target_link_libraries(qilin_analog_test PRIVATE qilin_warnings)
qilin_tool(qilin_analog_test)
add_test(NAME qilin_analog_test COMMAND qilin_analog_test)
add_executable(qilin_wii_ir_test host/tests/wii_ir_test.cpp)
target_include_directories(qilin_wii_ir_test PRIVATE host/include)
target_link_libraries(qilin_wii_ir_test PRIVATE qilin_warnings)
add_test(NAME qilin_wii_ir_test COMMAND qilin_wii_ir_test)

# The downloads of pinned sources, against files of this computer (no network).
add_test(NAME qilin_pinned_sources_test COMMAND ${CMAKE_COMMAND} "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/pinned-sources-test"
         -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/pinned_sources_test.cmake)
if(Python3_Interpreter_FOUND)  # against a server of the test's own: refused, wrong, gone
    add_test(NAME qilin_fetch_file_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fetch_file_test.py --cmake ${CMAKE_COMMAND})
    set_tests_properties(qilin_fetch_file_test PROPERTIES TIMEOUT 300)
endif()

# The Android launcher's saves zip and rules, on a desktop JVM where there is one.
if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    # GitHub's runners put an older Java first and name a 17 in JAVA_HOME_17_X64 (or _ARM64): FindJava looks at JAVA_HOME first.
    foreach(home "$ENV{JAVA_HOME_17_X64}" "$ENV{JAVA_HOME_17_ARM64}")
        if(home AND NOT DEFINED Java_JAVAC_EXECUTABLE)
            set(ENV{JAVA_HOME} "${home}")
            break()
        endif()
    endforeach()
    find_package(Java 17 COMPONENTS Development QUIET)
    # Java_FOUND, not only the programs: an older JDK on the path (a runner's Java 8) sets them too.
    if(Java_FOUND AND Java_JAVAC_EXECUTABLE AND Java_JAVA_EXECUTABLE AND NOT Java_VERSION VERSION_LESS 17)
        add_test(NAME toad_android_saves_test
                 COMMAND Python3::Interpreter -E ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_saves_test.py
                         --javac ${Java_JAVAC_EXECUTABLE} --java ${Java_JAVA_EXECUTABLE})
        # Its build of the game, ended in the middle and started again.
        add_executable(toad_phone_tools tools/tests/android/phone_tools.cpp)
        target_link_libraries(toad_phone_tools PRIVATE qilin_warnings)
        add_test(NAME toad_android_build_test
                 COMMAND Python3::Interpreter -E ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_build_test.py
                         --javac ${Java_JAVAC_EXECUTABLE} --java ${Java_JAVA_EXECUTABLE} --tools $<TARGET_FILE:toad_phone_tools>)
        set_tests_properties(toad_android_build_test PROPERTIES TIMEOUT 300)
    endif()
endif()

# More environment for the tests that open a Vulkan device (VAR=value;...): CI's LeakSanitizer run preloads the
# driver, so the loader's dlclose at vkDestroyInstance doesn't unmap it before the leak check, which then can't
# name (or suppress) what the driver keeps. Each list that adds such a test appends it (qilin_graphics_test_env).
set(QILIN_GRAPHICS_TEST_ENV "" CACHE STRING "Extra environment for the tests that draw (VAR=value;...)")
function(qilin_graphics_test_env)
    if(QILIN_GRAPHICS_TEST_ENV)
        set_property(TEST ${ARGN} APPEND PROPERTY ENVIRONMENT ${QILIN_GRAPHICS_TEST_ENV})
    endif()
endfunction()
if(QILIN_HOST)
    qilin_graphics_test_env(qilin_vktest qilin_padtest)
endif()

# The guest CPU helpers (nx/cpu.h) use GNU extensions: GCC or Clang (clang-cl on Windows), not MSVC's own compiler.
# What includes them (the core, and the libraries' host functions) is built only with those.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(TOAD_CORE ON)
endif()

# ---- The runtime's libraries (docs/runtime-interfaces.md): graphics translation, audio, input, engine hooks, fonts ----
foreach(lib pacing gpu render post audio hid game font replay save settings)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/runtime/${lib}/CMakeLists.txt)
        add_subdirectory(runtime/${lib})
    endif()
endforeach()

# ---- The runtime core (docs/runtime-interfaces.md): loader, memory, kernel, services (TOAD_CORE, above) ----
if(TOAD_CORE)
    add_library(toad_core STATIC
        runtime/src/platform.cpp runtime/src/nso_image.cpp runtime/src/loader.cpp runtime/src/memory.cpp
        runtime/src/kernel.cpp runtime/src/guest_sched.cpp runtime/src/svc_process.cpp runtime/src/ipc.cpp runtime/src/svc_misc.cpp runtime/src/svc_settings.cpp
        runtime/src/hle_fs.cpp runtime/src/read_ahead.cpp runtime/src/hle_system.cpp runtime/src/hle_vi.cpp runtime/src/game_layout.cpp
        runtime/src/nvn/nvn_entry.cpp runtime/src/nvn/nvn_device.cpp
        runtime/src/nvn/nvn_texture_layout.cpp runtime/src/nvn/nvn_objects.cpp runtime/src/nvn/nvn_queue.cpp
        runtime/src/nvn/nvn_program.cpp runtime/src/nvn/nvn_draw.cpp)
    # render.hpp includes the gpu library's shader.hpp
    target_include_directories(toad_core PUBLIC runtime/include runtime/render/include runtime/gpu/include
        PRIVATE runtime/src)
    if(TARGET toad_gpu)  # programs: their SPIR-V from the shader pack
        target_compile_definitions(toad_core PRIVATE TOAD_GPU=1)
        target_link_libraries(toad_core PRIVATE toad_gpu)
    endif()
    if(TARGET toad_replay)  # replays (runtime/replay): the core's clocks and presents defer to them
        target_compile_definitions(toad_core PRIVATE TOAD_REPLAY=1)
        target_include_directories(toad_core PRIVATE $<TARGET_PROPERTY:toad_replay,INTERFACE_INCLUDE_DIRECTORIES>)
    endif()
    if(NOT TARGET toad_render)  # no renderer in this build: the NVN layer's calls go nowhere
        target_sources(toad_core PRIVATE runtime/src/nvn/render_null.cpp)
    endif()
    if(APPLE)  # the system's preferred language, for an app opened without LANG (runtime/src/language.hpp)
        target_sources(toad_core PRIVATE runtime/src/language_apple.cpp)
        target_link_libraries(toad_core PRIVATE "-framework CoreFoundation")
    endif()
    target_link_libraries(toad_core PUBLIC qilin_paths qilin_rt PRIVATE toad_pacing toad_save qilin_warnings)
    find_package(Threads REQUIRED)
    target_link_libraries(toad_core PUBLIC Threads::Threads)
    # The guest's 128-bit exclusive pairs (nx/cpu.h) are 16-byte atomics: cmpxchg16b on x86-64, inline.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT APPLE)
        target_compile_options(toad_core PUBLIC -mcx16)
    endif()

    # The LZ4 and NSO reader on data made here.
    add_executable(toad_nso_test runtime/tests/nso_test.cpp)
    target_include_directories(toad_nso_test PRIVATE runtime/src)
    target_link_libraries(toad_nso_test PRIVATE toad_core qilin_warnings)
    add_test(NAME toad_nso_test COMMAND toad_nso_test)

    # The guest's address ranges are reserved at fixed places (runtime.h). On Windows, ASLR (high-entropy on 64-bit)
    # also places the process's own bottom-up memory (thread stacks, heaps) at random below 1 TiB, now and then inside
    # them; without it that memory stays low. Every program that reserves them is linked so: the game and its test.
    function(toad_fixed_base target)
        if(WIN32 AND NOT MSVC)
            target_link_options(${target} PRIVATE -Wl,--no-dynamicbase)
        elseif(MSVC)
            target_link_options(${target} PRIVATE /DYNAMICBASE:NO)
        endif()
    endfunction()

    function(toad_link_program target)
        # Keep the objects that register host functions and services at startup.
        foreach(lib ${TOAD_RUNTIME_LIBRARIES})
            target_link_libraries(${target} PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${lib}>")
        endforeach()
        toad_fixed_base(${target})
        if(WIN32 AND NOT MSVC)
            target_link_options(${target} PRIVATE -Wl,--stack,16777216)
        endif()
    endfunction()

    # The guest's fixed ranges reserved at their addresses (exactly, and never over a mapping already there), in a
    # process laid out as the game's is (toad_fixed_base).
    # (platform.cpp alone: the rest of the core would bring the whole runtime with it)
    add_executable(toad_reserve_test runtime/tests/reserve_test.cpp runtime/src/platform.cpp runtime/src/memory.cpp)
    target_include_directories(toad_reserve_test PRIVATE runtime/src runtime/include)
    target_link_libraries(toad_reserve_test PRIVATE qilin_paths qilin_rt Threads::Threads qilin_warnings)
    toad_fixed_base(toad_reserve_test)
    add_test(NAME toad_reserve_test COMMAND toad_reserve_test)
    set_tests_properties(toad_reserve_test PROPERTIES SKIP_RETURN_CODE 77)

    # Two small modules loaded, one with damaged constants; and what a start without a whole one says as it stops.
    if(TARGET toad_gpu)
        add_executable(toad_loader_test runtime/tests/loader_test.cpp runtime/src/loader.cpp runtime/src/nso_image.cpp
            runtime/src/memory.cpp runtime/src/platform.cpp)
        target_compile_definitions(toad_loader_test PRIVATE TOAD_GPU=1)
        target_include_directories(toad_loader_test PRIVATE runtime/src runtime/include)
        target_link_libraries(toad_loader_test PRIVATE Threads::Threads toad_gpu qilin_paths qilin_rt qilin_warnings)
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND NOT APPLE)
            target_compile_options(toad_loader_test PRIVATE -mcx16)
        endif()
        toad_fixed_base(toad_loader_test)
        # (AddressSanitizer's own memory lies over all of the game's 39 bits: there it is only built.)
        if(NOT QILIN_SANITIZE MATCHES "(^|,)address(,|$)")
            add_test(NAME toad_loader_test COMMAND toad_loader_test)
            add_test(NAME toad_loader_missing_test COMMAND toad_loader_test missing)
            set_tests_properties(toad_loader_missing_test PROPERTIES PASS_REGULAR_EXPRESSION "FATAL: cannot open .*sdk .*extract or copy")
            add_test(NAME toad_loader_cut_test COMMAND toad_loader_test cut)
            set_tests_properties(toad_loader_cut_test PROPERTIES PASS_REGULAR_EXPRESSION "FATAL: .*sdk: segment past the end of the file")
            add_test(NAME toad_loader_left_out_test COMMAND toad_loader_test left-out)
            set_tests_properties(toad_loader_left_out_test PROPERTIES PASS_REGULAR_EXPRESSION "left out of this build: main.900, called from main.14.*FATAL: .*build the game again")
            add_test(NAME toad_loader_again_test COMMAND toad_loader_test again)
            set_tests_properties(toad_loader_again_test PROPERTIES PASS_REGULAR_EXPRESSION "FATAL: This build of the game stopped at a part")
            add_test(NAME toad_loader_middle_test COMMAND toad_loader_test middle)
            set_tests_properties(toad_loader_middle_test PROPERTIES PASS_REGULAR_EXPRESSION "FATAL: call to main.44 .*middle of a function")
        endif()
    endif()

    # The graphics driver loaded beside the window: with no driver, a slow, a hanging and a crashing one.
    if(TARGET Vulkan::Headers)
        add_executable(toad_driver_ahead_test runtime/tests/driver_ahead_test.cpp)
        target_include_directories(toad_driver_ahead_test PRIVATE runtime/src)
        target_link_libraries(toad_driver_ahead_test PRIVATE Vulkan::Headers Threads::Threads ${CMAKE_DL_LIBS} qilin_warnings)
        add_test(NAME toad_driver_ahead_test COMMAND toad_driver_ahead_test)
    endif()

    # What the kernel and the NVN layer keep for the session, bounded: threads' TLS memory used again, command
    # handles of empty lists sharing one entry.
    add_executable(toad_kernel_test runtime/tests/kernel_test.cpp)
    target_include_directories(toad_kernel_test PRIVATE runtime/src)
    target_link_libraries(toad_kernel_test PRIVATE Threads::Threads qilin_warnings)
    add_test(NAME toad_kernel_test COMMAND toad_kernel_test)

    # The kernel's waits with many threads at once: no wake lost, none counted twice.
    add_executable(toad_kernel_waits_test runtime/tests/kernel_waits_test.cpp runtime/src/kernel.cpp
        runtime/src/fine_condition.cpp runtime/src/long_frame.cpp)
    target_include_directories(toad_kernel_waits_test PRIVATE runtime/src runtime/include)
    target_link_libraries(toad_kernel_waits_test PRIVATE Threads::Threads qilin_warnings)
    add_test(NAME toad_kernel_waits_test COMMAND toad_kernel_waits_test)
    set_tests_properties(toad_kernel_waits_test PROPERTIES TIMEOUT 300)  # (4 s; by its own watch, not the clock, when threads hang)

    # The guest's tick counter leaves out the time the computer slept (runtime/src/guest_clock.hpp).
    add_executable(toad_guest_clock_test runtime/tests/guest_clock_test.cpp)
    target_include_directories(toad_guest_clock_test PRIVATE runtime/src)
    target_link_libraries(toad_guest_clock_test PRIVATE Threads::Threads qilin_warnings)
    add_test(NAME toad_guest_clock_test COMMAND toad_guest_clock_test)

    add_executable(toad_ipc_test runtime/tests/ipc_test.cpp runtime/src/ipc.cpp)
    target_include_directories(toad_ipc_test PRIVATE runtime/src runtime/include)
    target_link_libraries(toad_ipc_test PRIVATE Threads::Threads qilin_warnings)
    add_test(NAME toad_ipc_test COMMAND toad_ipc_test)

    # The NVN front end without a game: pools, buffers, samplers, textures and command lists, the driver's getters and
    # the renderer played by the test.
    if(TARGET toad_gpu)
        add_executable(toad_nvn_test runtime/tests/nvn_test.cpp runtime/src/nvn/nvn_objects.cpp
            runtime/src/nvn/nvn_texture_layout.cpp runtime/src/nvn/nvn_queue.cpp runtime/src/nvn/nvn_draw.cpp)
        target_include_directories(toad_nvn_test PRIVATE runtime/src runtime/include runtime/render/include
            runtime/gpu/include runtime/pacing/include)
        target_compile_definitions(toad_nvn_test PRIVATE TOAD_GPU=1)
        target_link_libraries(toad_nvn_test PRIVATE Threads::Threads toad_gpu qilin_rt qilin_warnings)
        add_test(NAME toad_nvn_test COMMAND toad_nvn_test)
    endif()

    # nn::fs's guest paths kept inside their mount (no "..", backslash or colon component; no exception on a name
    # that isn't UTF-8), and its writes' ranges (runtime/src/fs_guest.hpp).
    add_executable(toad_fs_guest_test runtime/tests/fs_guest_test.cpp)
    target_include_directories(toad_fs_guest_test PRIVATE runtime/src runtime/include)
    target_link_libraries(toad_fs_guest_test PRIVATE qilin_warnings)
    add_test(NAME toad_fs_guest_test COMMAND toad_fs_guest_test)

    # The game's files read before it asks for them: what is learned of their order, the course guessed from its data,
    # and the look at whether a packed file is whole (runtime/src/read_ahead.cpp).
    add_executable(toad_read_ahead_test runtime/tests/read_ahead_test.cpp runtime/src/read_ahead.cpp runtime/src/platform.cpp)
    target_include_directories(toad_read_ahead_test PRIVATE runtime/src runtime/include)
    target_link_libraries(toad_read_ahead_test PRIVATE Threads::Threads qilin_paths qilin_rt qilin_warnings)
    qilin_tool(toad_read_ahead_test)  # (std::counting_semaphore: macOS 11)
    add_test(NAME toad_read_ahead_test COMMAND toad_read_ahead_test)

    # The console's language from the player's locale, and the region that goes with it (runtime/src/language.hpp).
    add_executable(toad_language_test runtime/tests/language_test.cpp)
    target_include_directories(toad_language_test PRIVATE runtime/src)
    target_link_libraries(toad_language_test PRIVATE qilin_warnings)
    add_test(NAME toad_language_test COMMAND toad_language_test)
    add_executable(toad_switch_test runtime/tests/switch_test.cpp)
    target_include_directories(toad_switch_test PRIVATE runtime/include)
    target_link_libraries(toad_switch_test PRIVATE qilin_warnings)
    add_test(NAME toad_switch_test COMMAND toad_switch_test)


    # layout.txt as players write it by hand: its forms read, its mistakes named with their line (game_layout.cpp).
    add_executable(toad_layout_test runtime/tests/layout_test.cpp)
    target_include_directories(toad_layout_test PRIVATE runtime/src)
    target_link_libraries(toad_layout_test PRIVATE toad_core qilin_warnings)
    add_test(NAME toad_layout_test COMMAND toad_layout_test)

    # The program's own code (boot, wiring), as a library: the player kit ships it without the game's code.
    add_library(toad_program STATIC runtime/src/main.cpp)
    target_include_directories(toad_program PRIVATE runtime/src)
    target_compile_definitions(toad_program PRIVATE TOAD_VERSION="${PROJECT_VERSION}")  # (the log's first line)
    target_link_libraries(toad_program PUBLIC toad_core PRIVATE qilin_warnings)
    set(TOAD_RUNTIME_LIBRARIES toad_program toad_core)
    foreach(lib toad_gpu toad_render toad_audio toad_hid toad_game toad_font toad_replay toad_settings toad_settings_apply
                toad_settings_menu toad_save toad_save_ask toad_post)
        if(TARGET ${lib})
            string(TOUPPER ${lib} lib_upper)
            target_compile_definitions(toad_program PRIVATE ${lib_upper}=1)
            get_target_property(lib_type ${lib} TYPE)
            if(lib_type STREQUAL "OBJECT_LIBRARY")  # host functions only: into toad_hle below
                target_include_directories(toad_program PRIVATE $<TARGET_PROPERTY:${lib},INTERFACE_INCLUDE_DIRECTORIES>)
                list(APPEND TOAD_OBJECT_LIBRARIES ${lib})
            else()
                target_link_libraries(toad_program PRIVATE ${lib})
                list(APPEND TOAD_RUNTIME_LIBRARIES ${lib})
            endif()
        endif()
    endforeach()
    # The libraries' NX_HLE registrations (object libraries), gathered in one archive the program takes whole.
    set(hle_objects "")
    foreach(hle toad_audio_hle toad_font_hle ${TOAD_OBJECT_LIBRARIES})
        if(TARGET ${hle})
            list(APPEND hle_objects $<TARGET_OBJECTS:${hle}>)
            target_include_directories(toad_program PRIVATE $<TARGET_PROPERTY:${hle},INTERFACE_INCLUDE_DIRECTORIES>)
        endif()
    endforeach()
    if(hle_objects)
        add_library(toad_hle STATIC ${hle_objects})
        list(APPEND TOAD_RUNTIME_LIBRARIES toad_hle)
    endif()
    if(QILIN_HOST)
        target_link_libraries(toad_program PRIVATE qilin_host SDL3::SDL3-static)  # (SDL: the window's size)
        target_compile_definitions(toad_program PRIVATE TOAD_HAS_HOST=1)
        target_sources(toad_program PRIVATE runtime/src/host_loop.cpp)
    endif()

    if(TARGET toad_replay AND TARGET toad_hid)
        add_executable(toad_scheduler_test runtime/tests/scheduler_test.cpp runtime/src/guest_sched.cpp
                       runtime/hid/src/mapping.cpp)
        if(TARGET qilin_host)
            target_sources(toad_scheduler_test PRIVATE host/src/capture.cpp)
        endif()
        target_include_directories(toad_scheduler_test PRIVATE runtime/src)
        target_compile_definitions(toad_scheduler_test PRIVATE TOAD_REPLAY=1)
        target_link_libraries(toad_scheduler_test PRIVATE Threads::Threads toad_replay qilin_rt qilin_warnings)
        add_test(NAME toad_scheduler_test COMMAND toad_scheduler_test)
        set_tests_properties(toad_scheduler_test PROPERTIES TIMEOUT 60 ENVIRONMENT "TOAD_REPLAY_THREADS=")
    endif()

    if(QILIN_HOST AND TARGET toad_render AND TARGET toad_replay AND Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
        add_executable(toad_replay_fixture runtime/tests/replay_fixture.cpp)
        toad_link_program(toad_replay_fixture)
        target_link_libraries(toad_replay_fixture PRIVATE qilin_warnings)
        set(native_replay_modes layout replay)
        if(QILIN_SANITIZE MATCHES "(^|,)address(,|$)")
            # AddressSanitizer's shadow occupies the fixed guest-memory ranges.
            set(native_replay_modes inspect)
        endif()
        foreach(mode IN LISTS native_replay_modes)
            add_test(NAME toad_native_${mode}_test
                     COMMAND Python3::Interpreter -E ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/native_replay_test.py
                             $<TARGET_FILE:toad_replay_fixture> ${mode})
            set_tests_properties(toad_native_${mode}_test PROPERTIES TIMEOUT 400 SKIP_RETURN_CODE 77)
        endforeach()
    endif()

    # The program: the runtime and the game's recompiled code, from TOAD_GENERATED (the folder `python -m recomp`
    # wrote main/ and sdk/ to). Without it, only the libraries and their tests are built.
    set(TOAD_GENERATED "" CACHE PATH "Recompiled code: the folder holding main/ and sdk/")
    # As the players' builds have it (the launcher compiles for the computer it runs on): -march=native. Needed for any
    # measurement of the game's speed.
    set(TOAD_LIFTED_FLAGS "" CACHE STRING "Further options for the recompiled code (-march=native: as a player's build)")
    separate_arguments(toad_lifted_flags NATIVE_COMMAND "${TOAD_LIFTED_FLAGS}")
    if(TOAD_GENERATED AND EXISTS "${TOAD_GENERATED}/main/table.cpp")
        foreach(mod main sdk)
            file(GLOB src CONFIGURE_DEPENDS "${TOAD_GENERATED}/${mod}/*.cpp")
            add_library(toad_${mod} STATIC ${src})
            target_include_directories(toad_${mod} PRIVATE runtime/include "${TOAD_GENERATED}/${mod}")
            target_link_libraries(toad_${mod} PRIVATE toad_core)  # (its compile options: -mcx16)
            # Generated code: optimized even in Debug builds (unoptimized it is too slow to play), no warnings, and
            # no contraction: the guest's fused operations are std::fma, its others must round as they do.
            target_compile_options(toad_${mod} PRIVATE -O2 -w -fno-strict-aliasing -ffp-contract=off
                                   # A guest loop that only waits (for another thread, or for ever) is a loop, too:
                                   # C++ lets the compiler assume that one without effects ends.
                                   -fno-finite-loops ${toad_lifted_flags})
            if(NOT APPLE)
                target_compile_options(toad_${mod} PRIVATE -fomit-frame-pointer)  # (toad-kit.cmake)
            endif()
            if(NOT WIN32)
                target_compile_options(toad_${mod} PRIVATE -fvisibility=hidden)
            endif()
        endforeach()
        add_executable(captaintoad runtime/tests/empty.cpp)
        toad_link_program(captaintoad)
        target_link_libraries(captaintoad PRIVATE toad_main toad_sdk qilin_warnings)
    endif()
endif()

if(TOAD_CORE AND QILIN_HOST)
    # (toad_pacing: the core's and the engine hooks' own library, linked to them, not one of the program's above.)
    toad_player_kit(LIBRARIES ${TOAD_RUNTIME_LIBRARIES} toad_pacing qilin_host qilin_rt qilin_imgui qilin_volk SDL3-static)
endif()

# Every kind of file the program reads, damaged thousands of ways: refused or read, never a crash or a hang.
if(TOAD_CORE AND TARGET toad_switch_fs AND TARGET toad_gpu AND TARGET toad_font AND TARGET toad_hid)
    add_executable(toad_damage_test runtime/tests/damage_test.cpp runtime/src/nso_image.cpp runtime/hid/src/vibration.cpp)
    target_include_directories(toad_damage_test PRIVATE runtime/src runtime/include runtime/hid/include)
    target_link_libraries(toad_damage_test PRIVATE toad_switch_fs toad_gpu toad_font qilin_rt qilin_warnings)
    if(TARGET toad_render)
        target_compile_definitions(toad_damage_test PRIVATE TOAD_TEST_PIPELINES)
        target_include_directories(toad_damage_test PRIVATE runtime/render/src)
        target_link_libraries(toad_damage_test PRIVATE toad_render)
    endif()
    if(TARGET toad_settings)
        target_compile_definitions(toad_damage_test PRIVATE TOAD_TEST_SETTINGS)
        target_link_libraries(toad_damage_test PRIVATE toad_settings)
    endif()
    add_test(NAME toad_damage_test COMMAND toad_damage_test)
endif()

# ---- Switch tools and the lifter (Python): checked without game files ----
if(Python3_FOUND)
    add_test(NAME toad_switch_formats_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/switch_formats_test.py)
    add_test(NAME toad_lifter_opt_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/lifter_opt_test.py)
    # The lifter's files written on several processes as on one, stale ones removed, --stamp (recomp/files.py).
    add_test(NAME toad_lift_files_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/lift_files_test.py)
    add_test(NAME toad_cpu_semantics_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/cpu_semantics_test.py)
    # Both compile and run a generated C++ program; they used to rebuild zig's C++ library on every run (a fresh
    # cache), past 300 s under load. With a shared cache, measured 2026-12-17: lifter 59 s and semantics 28 s on a
    # busy computer, up to 375 s and 231 s with every core taken by parallel builds (10 runs each). The limit leaves
    # room for that and a cold cache on a slow runner, and overrides a shorter ctest --timeout.
    set_tests_properties(toad_lifter_opt_test toad_cpu_semantics_test PROPERTIES TIMEOUT 1200)
    # The shader cache's builder and the reading of the shader archives, on made-up archives (no game, no translator run).
    add_test(NAME toad_shader_archives_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/shader_archives_test.py)
    add_test(NAME toad_shader_cache_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/shader_cache_test.py)
    add_test(NAME toad_spirv_embed_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/spirv_embed_test.py)
    # A shader of the window's or its passes' changed, and the SPIR-V in host/src not made again.
    add_test(NAME toad_host_shaders
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/gpu/gen_host_shaders.py --check-sources)
    add_test(NAME toad_translator_publish_test
             COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/translator_publish_test.py)
endif()
# The shell scripts (the build script, the packaging and checks) parsed by sh and bash: bash once
# failed to parse a quote inside ${...} that sh took (Simpsons Road Rage's build script).
if(Python3_Interpreter_FOUND)
    add_test(NAME toad_shell_syntax_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/shell_syntax_test.py)
    set_tests_properties(toad_shell_syntax_test PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME toad_kept_names COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check/kept_names.py)
    add_test(NAME toad_content_check_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/content_check_test.py)
    set_tests_properties(toad_content_check_test PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME toad_bench_sample_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/bench_sample_test.py)
    add_test(NAME toad_android_package_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/android_package_test.py)
    add_test(NAME toad_java_api_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/java_api_test.py)
    add_test(NAME toad_menu_text_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/menu_text_test.py)
    add_test(NAME toad_stage_list_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/stage_list_test.py)
    add_test(NAME toad_fsr3_sdk_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/fsr3_sdk_test.py)
    add_test(NAME toad_package_path_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/package_path_test.py)
    set_tests_properties(toad_package_path_test PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME toad_names_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/names_test.py)
    add_test(NAME toad_player_kit_scripts_test COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/tests/player_kit_scripts_test.py)
    set_tests_properties(toad_player_kit_scripts_test PROPERTIES SKIP_RETURN_CODE 77)
endif()
