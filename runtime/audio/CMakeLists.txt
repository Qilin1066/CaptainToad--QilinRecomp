# The audio renderer (docs/runtime-interfaces.md section 5): the nn::audio client and the renderer behind it, on host
# pointers, with its tests. Also builds on its own: cmake -S runtime/audio -B build-audio.
cmake_minimum_required(VERSION 3.25)
if(NOT DEFINED PROJECT_NAME)
    project(toad_audio LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
    enable_testing()
endif()
if(NOT TARGET qilin_warnings)
    add_library(qilin_warnings INTERFACE)
    if(MSVC)
        target_compile_options(qilin_warnings INTERFACE /W4 /permissive- /utf-8 /Zc:__cplusplus)
    else()
        target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
endif()

find_package(Threads REQUIRED)

add_library(toad_audio STATIC src/renderer.cpp src/client.cpp src/pump.cpp src/wav.cpp src/thread_priority.cpp)
target_include_directories(toad_audio PUBLIC include PRIVATE ../include)
target_link_libraries(toad_audio PUBLIC Threads::Threads qilin_rt PRIVATE qilin_warnings)

# The imports' NX_HLE registrations: an object library, so the static registrars are linked into the program.
# Needs the runtime core's nx/runtime.h (GNU builtins: Clang or GCC, as the core); the core links it into the game.
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../include/nx/runtime.h AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    add_library(toad_audio_hle OBJECT hle/hle_audio.cpp)
    target_include_directories(toad_audio_hle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../include)
    target_link_libraries(toad_audio_hle PUBLIC toad_audio PRIVATE qilin_warnings)
endif()

add_executable(toad_audio_test tests/audio_test.cpp)
target_link_libraries(toad_audio_test PRIVATE toad_audio qilin_warnings)
foreach(t adpcm pcm_formats resample wire_layout update_roundtrip voice_lifecycle mix_levels submix downmix
          biquad aux_rings circular_sink memory_pools performance pump pump_resync starved stream_blocks wav paced_pump
          pump_lifecycle pump_hurry ends joins random_changes random_queues wav_recorder)
    add_test(NAME toad_audio_${t} COMMAND toad_audio_test ${t})
endforeach()
